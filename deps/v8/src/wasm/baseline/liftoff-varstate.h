// Copyright 2024 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_WASM_BASELINE_LIFTOFF_VARSTATE_H_
#define V8_WASM_BASELINE_LIFTOFF_VARSTATE_H_

#include <type_traits>

#include "src/base/bit-field.h"
#include "src/wasm/baseline/liftoff-register.h"
#include "src/wasm/wasm-value.h"

namespace v8::internal::wasm {

// Aligned to 8 bytes so copies compile to a single 64-bit load/store.
class alignas(8) LiftoffVarState {
 public:
  // Bit-encoded so kRegister == 0b00, kStack == 0b01, kIntConst == 0b10.
  // All three predicates (`is_reg()`, `is_stack()`, `is_const()`) compile to a
  // single bit test (`test`/`tst`) via LocationField / IsStackBit / IsConstBit.
  enum Location : uint8_t { kRegister = 0, kStack = 1, kIntConst = 2 };

 private:
  // Packed 8-byte representation:
  //   meta_ (uint32_t):
  //     bit 0:       IsStackBit (kStack = 0b01)
  //     bit 1:       IsConstBit (kIntConst = 0b10; kRegister = 0b00)
  //     bits 2..27:  spill offset / 4 (4-byte aligned, range [0, 256 MiB))
  //     bits 28..31: ValueKind (4 bits, covers kVoid..kBottom)
  //   payload_ (uint32_t):
  //     kRegister: LiftoffRegister::liftoff_code() (zero-extended)
  //     kIntConst: static_cast<uint32_t>(constant value)
  //     kStack:    always 0 (so IsIdenticalTo matches identical stack slots)
  using IsStackBit = base::BitField<bool, 0, 1>;
  using IsConstBit = IsStackBit::Next<bool, 1>;
  using LocationField = base::BitField<Location, 0, 2>;
  using SpillOffsetField = LocationField::Next<uint32_t, 26>;
  using ValueKindField = SpillOffsetField::Next<ValueKind, 4>;

  static_assert(LocationField::kMask ==
                base::BitFieldUnion<IsStackBit, IsConstBit>::kMask);
  static_assert(LocationField::encode(kRegister) == 0);
  static_assert(LocationField::encode(kStack) == IsStackBit::kMask);
  static_assert(LocationField::encode(kIntConst) == IsConstBit::kMask);
  // Spill offsets are 4-byte aligned, matching kShift == 2 == log2(4), so raw
  // byte offsets align directly with SpillOffsetField::kMask (0x0FFFFFFC). This
  // makes kMaxSpillOffset == kMask exact and lets `& ~kMask` validate sign,
  // alignment, and range in a single check.
  static_assert(SpillOffsetField::kShift == 2);
  static_assert(ValueKindField::is_valid(kBottom));
  static_assert(ValueKindField::kLastUsedBit == 31);

 public:
  // Maximum representable spill offset (~256 MiB, 4-byte aligned).
  static constexpr int kMaxSpillOffset =
      static_cast<int>(SpillOffsetField::kMask);

  LiftoffVarState(ValueKind kind, int offset)
      : meta_(EncodeMeta(kStack, kind, offset)), payload_(0) {}
  LiftoffVarState(ValueKind kind, LiftoffRegister r, int offset)
      : meta_(EncodeMeta(kRegister, kind, offset)),
        payload_(static_cast<uint32_t>(r.liftoff_code())) {
    DCHECK_EQ(r.reg_class(), reg_class_for(kind));
  }
  LiftoffVarState(ValueKind kind, int32_t i32_const, int offset)
      : meta_(EncodeMeta(kIntConst, kind, offset)),
        payload_(static_cast<uint32_t>(i32_const)) {
    DCHECK(kind == kI32 || kind == kI64 || kind == kF32 || kind == kF64);
  }

  bool is_stack() const {
    DCHECK(!(IsStackBit::decode(meta_) && IsConstBit::decode(meta_)));
    return IsStackBit::decode(meta_);
  }
  bool is_gp_reg() const { return is_reg() && reg().is_gp(); }
  bool is_fp_reg() const { return is_reg() && reg().is_fp(); }
  bool is_simd128_reg() const { return is_reg() && reg().is_simd128(); }
  bool is_gp_reg_pair() const { return is_reg() && reg().is_gp_pair(); }
  bool is_fp_reg_pair() const { return is_reg() && reg().is_fp_pair(); }
  bool is_reg() const { return loc() == kRegister; }
  bool is_const() const {
    DCHECK(!(IsStackBit::decode(meta_) && IsConstBit::decode(meta_)));
    return IsConstBit::decode(meta_);
  }

  ValueKind kind() const { return ValueKindField::decode(meta_); }

  Location loc() const {
    DCHECK(!(IsStackBit::decode(meta_) && IsConstBit::decode(meta_)));
    return LocationField::decode(meta_);
  }

  // The constant as 32-bit value, to be sign-extended if {kind()} is 64-bit.
  int32_t i32_const() const {
    DCHECK_EQ(loc(), kIntConst);
    return static_cast<int32_t>(payload_);
  }
  WasmValue constant() const {
    DCHECK_EQ(loc(), kIntConst);
    int32_t val = i32_const();
    switch (kind()) {
      case kI32:
        return WasmValue(val);
      case kI64:
        return WasmValue(int64_t{val});
      case kF32:
        return WasmValue(Float32::FromBits(static_cast<uint32_t>(val)));
      case kF64:
        return WasmValue(
            Float64::FromBits(static_cast<uint64_t>(int64_t{val})));
      default:
        UNREACHABLE();
    }
  }

  int offset() const {
    return static_cast<int>(SpillOffsetField::decode(meta_)
                            << SpillOffsetField::kShift);
  }
  void set_offset(int offset) {
    meta_ =
        SpillOffsetField::update_unchecked(meta_, CheckedSpillOffset(offset));
  }
  LiftoffVarState WithOffset(int offset) const {
    LiftoffVarState copy = *this;
    copy.set_offset(offset);
    return copy;
  }

  Register gp_reg() const { return reg().gp(); }
  DoubleRegister fp_reg() const { return reg().fp(); }
  LiftoffRegister reg() const {
    DCHECK_EQ(loc(), kRegister);
    return LiftoffRegister::from_liftoff_code(static_cast<int>(payload_));
  }
  RegClass reg_class() const { return reg().reg_class(); }

  void MakeStack() {
    // Reconstruct the slot so payload_ is zeroed (for IsIdenticalTo) in a
    // single 64-bit store.
    *this = LiftoffVarState(kind(), offset());
  }

  void MakeRegister(LiftoffRegister r) {
    meta_ = LocationField::update(meta_, kRegister);
    payload_ = static_cast<uint32_t>(r.liftoff_code());
  }

  // Returns whether {other} has the exact same representation, i.e. the same
  // kind and spill offset, and is in the same location (the same register, or
  // the same constant, or both are stack slots). This is a single 64-bit
  // comparison.
  bool IsIdenticalTo(LiftoffVarState other) const {
    static_assert(sizeof(LiftoffVarState) == sizeof(uint64_t));
    static_assert(std::has_unique_object_representations_v<LiftoffVarState>);
    DCHECK_IMPLIES(is_stack(), payload_ == 0);
    DCHECK_IMPLIES(other.is_stack(), other.payload_ == 0);
    return base::bit_cast<uint64_t>(*this) == base::bit_cast<uint64_t>(other);
  }

  // Copy src to this, except for offset, since src and this could have been
  // from different stack states.
  void Copy(LiftoffVarState src) {
    meta_ = (meta_ & SpillOffsetField::kMask) |
            (src.meta_ & ~SpillOffsetField::kMask);
    payload_ = src.payload_;
  }

 private:
  [[noreturn]] V8_NOINLINE V8_EXPORT_PRIVATE static void
  HandleInvalidSpillOffset(int offset);

  static uint32_t CheckedSpillOffset(int offset) {
    if (V8_UNLIKELY(
            (static_cast<uint32_t>(offset) & ~SpillOffsetField::kMask) != 0)) {
      HandleInvalidSpillOffset(offset);
    }
    return static_cast<uint32_t>(offset) >> SpillOffsetField::kShift;
  }

  static uint32_t EncodeMeta(Location loc, ValueKind kind, int offset) {
    return ValueKindField::encode(kind) |
           SpillOffsetField::encode_unchecked(CheckedSpillOffset(offset)) |
           LocationField::encode(loc);
  }

  uint32_t meta_;
  uint32_t payload_;
};

static_assert(sizeof(LiftoffVarState) == 8);
static_assert(alignof(LiftoffVarState) == 8);

std::ostream& operator<<(std::ostream& os, LiftoffVarState);

ASSERT_TRIVIALLY_COPYABLE(LiftoffVarState);
}  // namespace v8::internal::wasm

#endif  // V8_WASM_BASELINE_LIFTOFF_VARSTATE_H_
