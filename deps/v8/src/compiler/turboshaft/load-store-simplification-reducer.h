// Copyright 2023 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_COMPILER_TURBOSHAFT_LOAD_STORE_SIMPLIFICATION_REDUCER_H_
#define V8_COMPILER_TURBOSHAFT_LOAD_STORE_SIMPLIFICATION_REDUCER_H_

#include "src/codegen/macro-assembler.h"
#include "src/compiler/turboshaft/assembler.h"
#include "src/compiler/turboshaft/operation-matcher.h"
#include "src/compiler/turboshaft/operations.h"
#include "src/compiler/turboshaft/phase.h"
#include "src/compiler/turboshaft/value-numbering-reducer.h"

namespace v8::internal::compiler::turboshaft {

#include "src/compiler/turboshaft/define-assembler-macros.inc"

// Turboshaft's loads and stores follow the pattern of
// *(base + index * element_size_log2 + displacement), but some architectures
// are more restrictive and only support a simpler addressing mode.
// LoadStoreSimplificationReducer transforms these loads/stores into
// architecture-compatible ones.
#define V8_TARGET_ARCH_RESTRICTIVE_LOAD_STORE                             \
  V8_TARGET_ARCH_ARM64 || V8_TARGET_ARCH_ARM || V8_TARGET_ARCH_RISCV64 || \
      V8_TARGET_ARCH_LOONG64 || V8_TARGET_ARCH_MIPS64 ||                  \
      V8_TARGET_ARCH_PPC64 || V8_TARGET_ARCH_RISCV32

struct LoadStoreSimplificationConfiguration {
  // TODO(12783): This needs to be extended for all architectures that don't
  // have loads with the base + index * element_size + offset pattern.
#if V8_TARGET_ARCH_RESTRICTIVE_LOAD_STORE
  // By setting {kMinOffset} > {kMaxOffset}, we ensure that all offsets
  // (including 0) are merged into the computed index.
  static constexpr int32_t kMinOffset = 1;
  static constexpr int32_t kMaxOffset = 0;
  // Turboshaft's loads and stores follow the pattern of
  // *(base + index * element_size_log2 + displacement), but architectures
  // typically support only a limited `element_size_log2`.
  static constexpr int kMaxElementSizeLog2 = 0;
#elif V8_TARGET_ARCH_S390X
  // s390x supports *(base + index + displacement), element_size isn't
  // supported.
  static constexpr int32_t kDisplacementBits = 20;  // 20 bit signed integer.
  static constexpr int32_t kMinOffset =
      -(static_cast<int32_t>(1) << (kDisplacementBits - 1));
  static constexpr int32_t kMaxOffset =
      (static_cast<int32_t>(1) << (kDisplacementBits - 1)) - 1;
  static constexpr int kMaxElementSizeLog2 = 0;
#else
  // We don't want to encode INT32_MIN in the offset because instruction
  // selection might not be able to put this into an immediate operand.
  static constexpr int32_t kMinOffset = std::numeric_limits<int32_t>::min() + 1;
  static constexpr int32_t kMaxOffset = std::numeric_limits<int32_t>::max();
  // Turboshaft's loads and stores follow the pattern of
  // *(base + index * element_size_log2 + displacement), but architectures
  // typically support only a limited `element_size_log2`.
  static constexpr int kMaxElementSizeLog2 = 3;
#endif
};

// This reducer simplifies Turboshaft's "complex" loads and stores into
// simplified ones that are supported on the given target architecture.
template <class Next>
class LoadStoreSimplificationReducer : public Next,
                                       LoadStoreSimplificationConfiguration {
 public:
  TURBOSHAFT_REDUCER_BOILERPLATE(LoadStoreSimplification)

  OpIndex REDUCE(Load)(OpIndex base, OptionalOpIndex index, LoadOp::Kind kind,
                       MemoryRepresentation loaded_rep,
                       RegisterRepresentation result_rep, int32_t offset,
                       uint8_t element_size_log2, GCReordering gc_reordering) {
    SimplifyLoadStore(base, index, kind, offset, element_size_log2,
                      loaded_rep.SizeInBytesLog2(), !kind.tagged_base);
    return Next::ReduceLoad(base, index, kind, loaded_rep, result_rep, offset,
                            element_size_log2, gc_reordering);
  }

  OpIndex REDUCE(Store)(OpIndex base, OptionalOpIndex index, OpIndex value,
                        StoreOp::Kind kind, MemoryRepresentation stored_rep,
                        WriteBarrierKind write_barrier, int32_t offset,
                        uint8_t element_size_log2,
                        bool maybe_initializing_or_transitioning,
                        TrustedPointerTag maybe_trusted_pointer_tag) {
    SimplifyLoadStore(base, index, kind, offset, element_size_log2,
                      stored_rep.SizeInBytesLog2(),
                      (write_barrier == WriteBarrierKind::kNoWriteBarrier &&
                       !kind.tagged_base));
    if (write_barrier != WriteBarrierKind::kNoWriteBarrier &&
        !index.has_value() && __ Get(base).template Is<ConstantOp>()) {
      const ConstantOp& const_base = __ Get(base).template Cast<ConstantOp>();
      if (const_base.IsIntegral() ||
          const_base.kind == ConstantOp::Kind::kSmi) {
        // It never makes sense to have a WriteBarrier for a store to a raw
        // address. We should thus be in unreachable code.
        // The instruction selector / register allocator don't handle this very
        // well, so it's easier to emit an Unreachable rather than emitting a
        // weird store that will never be executed.
        __ Unreachable();
        return OpIndex::Invalid();
      }
    }
    return Next::ReduceStore(base, index, value, kind, stored_rep,
                             write_barrier, offset, element_size_log2,
                             maybe_initializing_or_transitioning,
                             maybe_trusted_pointer_tag);
  }

  OpIndex REDUCE(AtomicWord32Pair)(V<WordPtr> base, OptionalV<WordPtr> index,
                                   OptionalV<Word32> value_low,
                                   OptionalV<Word32> value_high,
                                   OptionalV<Word32> expected_low,
                                   OptionalV<Word32> expected_high,
                                   AtomicWord32PairOp::Kind kind,
                                   int32_t offset) {
    if (kind == AtomicWord32PairOp::Kind::kStore ||
        kind == AtomicWord32PairOp::Kind::kLoad) {
      if (!index.valid()) {
        index = __ IntPtrConstant(offset);
        offset = 0;
      } else if (offset != 0) {
        index = __ WordPtrAdd(index.value(), offset);
        offset = 0;
      }
    }
    return Next::ReduceAtomicWord32Pair(base, index, value_low, value_high,
                                        expected_low, expected_high, kind,
                                        offset);
  }

 private:
  bool CanEncodeOffset(int32_t offset, bool tagged_base) const {
    // If the base is tagged we also need to subtract the kHeapObjectTag
    // eventually.
    const int32_t min = kMinOffset + (tagged_base ? kHeapObjectTag : 0);
    return min <= offset && offset <= kMaxOffset;
  }

  void SimplifyLoadStore(OpIndex& base, OptionalOpIndex& index,
                         LoadOp::Kind& kind, int32_t& offset,
                         uint8_t& element_size_log2, uint8_t access_size_log2,
                         bool allow_base_index_hoisting) {
    if (element_size_log2 > kMaxElementSizeLog2) {
      DCHECK(index.valid());
      index = __ WordPtrShiftLeft(index.value(), element_size_log2);
      element_size_log2 = 0;
    }

    if (!CanEncodeOffset(offset, kind.tagged_base)) {
      intptr_t displacement = offset;
      if (kind.tagged_base) {
        kind.tagged_base = false;
        displacement = static_cast<intptr_t>(
            static_cast<uintptr_t>(displacement) - kHeapObjectTag);
        base = __ BitcastHeapObjectToWordPtr(base);
      }
      offset = 0;
      // If an index is present, the element_size_log2 is changed to zero.
      // So any load follows the form *(base + offset). To simplify
      // instruction selection, both static and dynamic offsets are stored in
      // the index input.
      // As tagged loads result in modifying the offset by -1, those loads are
      // converted into raw loads (above).
      if (!index.has_value() || matcher_.MatchIntegralZero(index.value())) {
        if (allow_base_index_hoisting) {
          SplitDisplacement(base, displacement, access_size_log2);
        }
        index = __ IntPtrConstant(displacement);
        element_size_log2 = 0;
      } else {
        if (element_size_log2 != 0) {
          index = __ WordPtrShiftLeft(index.value(), element_size_log2);
          element_size_log2 = 0;
        }
        if (displacement != 0) {
#if V8_TARGET_ARCH_RESTRICTIVE_LOAD_STORE
          if (allow_base_index_hoisting) {
            // Hoist the *(base + index) out to a new base if possible to reduce
            // number of add ops from one per memory access to one per block of
            // memory accesses. Common subexpression elimination will get rid of
            // the redundant adds.
            DCHECK(!kind.tagged_base);
            base = __ WordPtrAdd(base, index.value());
            SplitDisplacement(base, displacement, access_size_log2);
            index = __ IntPtrConstant(displacement);
          } else {
            index = __ WordPtrAdd(index.value(), displacement);
          }
#else
          index = __ WordPtrAdd(index.value(), displacement);
#endif
        }
      }
      DCHECK_EQ(offset, 0);
      DCHECK_EQ(element_size_log2, 0);
    }
  }

  // Moves the upper bits of a {displacement} that takes several instructions
  // to materialize into the {base}, if the rest then fits the immediate offset
  // of the access. Common subexpression elimination shares the new base
  // between the accesses near each other.
  void SplitDisplacement(OpIndex& base, intptr_t& displacement,
                         uint8_t access_size_log2) {
#if V8_TARGET_ARCH_ARM64
    // A single movz or orr materializes these.
    unsigned n, imm_s, imm_r;
    if (internal::MacroAssembler::IsImmMovz(displacement, kXRegSizeInBits) ||
        internal::Assembler::IsImmLogical(displacement, kXRegSizeInBits, &n,
                                          &imm_s, &imm_r)) {
      return;
    }
    // The upper part has to fit the shifted immediate of an add.
    constexpr intptr_t kLowMask = (intptr_t{1} << 12) - 1;
    const intptr_t low = displacement & kLowMask;
    if (!internal::Assembler::IsImmAddSub(displacement - low)) return;
    if (!internal::Assembler::IsImmLSScaled(low, access_size_log2) &&
        !internal::Assembler::IsImmLSUnscaled(low)) {
      return;
    }
    base = __ WordPtrAdd(base, displacement - low);
    displacement = low;
#endif
  }

  OperationMatcher matcher_{__ output_graph()};
};

#undef V8_TARGET_ARCH_RESTRICTIVE_LOAD_STORE

#include "src/compiler/turboshaft/undef-assembler-macros.inc"

}  // namespace v8::internal::compiler::turboshaft

#endif  // V8_COMPILER_TURBOSHAFT_LOAD_STORE_SIMPLIFICATION_REDUCER_H_
