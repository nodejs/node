// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/synth.h"
#include "experimental/redline/wasm/synth_internal.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {
namespace wasm {
namespace detail {

namespace {

REDLINE_TUNABLE(kSynthGcArrayMaxLen, "wasm.synth.max_gc_array_len", 16, 1, 256,
                "maximum element count for synthesized GC arrays");
REDLINE_TUNABLE(kSynthGcArrayFixedMaxLen, "wasm.synth.max_gc_array_fixed_len",
                4, 0, 16,
                "maximum element count for synthesized array.new_fixed");
REDLINE_TUNABLE(kSynthGcMaxStructFields, "wasm.synth.max_gc_struct_fields", 8,
                0, 64, "maximum field count for synthesized struct.new");
REDLINE_TUNABLE(kSynthGcExistingRefChance, "wasm.synth.gc_existing_ref_chance",
                0.5, 0, 1,
                "probability of reusing a local or global ref in GC ops");

REDLINE_TUNABLE(kSynthTrapGcNullChance, "wasm.synth.trap_gc_null_chance", 0.05,
                0, 1, "probability of an unguarded nullable ref dereference");
REDLINE_TUNABLE(kSynthTrapGcCastChance, "wasm.synth.trap_gc_cast_chance", 0.05,
                0, 1, "probability of a trapping downcast in ref.cast");
REDLINE_TUNABLE(kSynthTrapGcOobChance, "wasm.synth.trap_gc_oob_chance", 0.05, 0,
                1, "probability of an unguarded GC array index or range");

uint32_t ArrayMaxLen() {
  return static_cast<uint32_t>(std::max(1, kSynthGcArrayMaxLen.AsInt()));
}

void EmitLeafI32(SynthContext& ctx, std::vector<uint8_t>* out) {
  if (!EmitLeaf(ctx, ValueType::I32(), out)) {
    EmitI32Const(ctx, 0, out);
  }
}

std::vector<uint32_t> MutableArrays(const ModuleAnalysis& analysis) {
  std::vector<uint32_t> arrays;
  for (uint32_t ti = 0; ti < analysis.types.size(); ++ti) {
    if (CanAllocArray(analysis, ti) && analysis.types[ti].element_mut) {
      arrays.push_back(ti);
    }
  }
  return arrays;
}

// Emits `if (ref.is_null src) <fallback> else <emit_non_null()> end` with
// single-result block type `result_type`.
template <typename FallbackFn, typename BodyFn>
bool EmitNullGuardedValue(SynthContext& ctx, const RefSource& src,
                          ValueType result_type, std::vector<uint8_t>* out,
                          FallbackFn emit_fallback, BodyFn emit_non_null) {
  std::vector<uint8_t> block_type;
  if (!EncodeSingleResultBlockType(ctx.analysis, result_type, &block_type)) {
    return false;
  }
  RollbackGuard guard(ctx, out);
  EmitRefSourceGet(ctx, src, out);
  AppendOpcode(ctx, kOpRefIsNull, out);
  AppendOpcode(ctx, kOpIf, out);
  out->insert(out->end(), block_type.begin(), block_type.end());
  if (!emit_fallback()) {
    return false;
  }
  AppendOpcode(ctx, kOpElse, out);
  if (!emit_non_null()) {
    return false;
  }
  AppendOpcode(ctx, kOpEnd, out);
  guard.Commit();
  return true;
}

// Emits `if (!ref.is_null src) <emit_non_null()> end`.
template <typename BodyFn>
bool EmitNullGuardedVoid(SynthContext& ctx, const RefSource& src,
                         std::vector<uint8_t>* out, BodyFn emit_non_null) {
  std::vector<uint8_t> void_bt;
  if (!EncodeBlockType(ValueType{ValueTypeKind::kVoid}, &void_bt)) {
    return false;
  }
  RollbackGuard guard(ctx, out);
  EmitRefSourceGet(ctx, src, out);
  AppendOpcode(ctx, kOpRefIsNull, out);
  AppendOpcode(ctx, kOpI32Eqz, out);
  AppendOpcode(ctx, kOpIf, out);
  out->insert(out->end(), void_bt.begin(), void_bt.end());
  if (!emit_non_null()) {
    return false;
  }
  AppendOpcode(ctx, kOpEnd, out);
  guard.Commit();
  return true;
}

std::optional<ValueType> TopOfHierarchy(const ModuleAnalysis& analysis,
                                        ValueType type) {
  if (type.IsIndexedRef() && type.type_index < analysis.types.size()) {
    const TypeDefInfo& td = analysis.types[type.type_index];
    if (td.kind == TypeDefKind::kFunction) {
      return ValueType::AbstractRef(ValueTypeKind::kFuncRef, true);
    }
    if (td.kind == TypeDefKind::kCont) {
      return std::nullopt;
    }
    return ValueType::AbstractRef(ValueTypeKind::kAnyRef, true);
  }
  switch (type.kind) {
    case ValueTypeKind::kFuncRef:
    case ValueTypeKind::kNoFuncRef:
      return ValueType::AbstractRef(ValueTypeKind::kFuncRef, true);
    case ValueTypeKind::kExternRef:
    case ValueTypeKind::kNoExternRef:
      return ValueType::AbstractRef(ValueTypeKind::kExternRef, true);
    case ValueTypeKind::kExnRef:
    case ValueTypeKind::kNoExnRef:
      return ValueType::AbstractRef(ValueTypeKind::kExnRef, true);
    case ValueTypeKind::kAnyRef:
    case ValueTypeKind::kEqRef:
    case ValueTypeKind::kI31Ref:
    case ValueTypeKind::kStructRef:
    case ValueTypeKind::kArrayRef:
    case ValueTypeKind::kNoneRef:
    case ValueTypeKind::kStringRef:
      return ValueType::AbstractRef(ValueTypeKind::kAnyRef, true);
    default:
      return std::nullopt;
  }
}

// Emits a bounded index for a freshly allocated array of length `known_len`
// (at least 1).
void EmitBoundedFreshIndex(SynthContext& ctx, uint32_t known_len,
                           bool allow_oob, std::vector<uint8_t>* out) {
  if (allow_oob) {
    EmitLeafI32(ctx, out);
    return;
  }
  if (known_len == 1 || ctx.rng.Coin()) {
    const int32_t idx = static_cast<int32_t>(ctx.rng.Index(known_len));
    EmitI32Const(ctx, idx, out);
    return;
  }
  // Dynamic leaf index reduced modulo `known_len`.
  EmitLeafI32(ctx, out);
  EmitI32Const(ctx, static_cast<int32_t>(known_len), out);
  AppendOpcode(ctx, kOpI32RemU, out);
}

bool EmitStructGet(SynthContext& ctx, ValueType type, int depth,
                   std::vector<uint8_t>* out) {
  struct FieldCand {
    uint32_t ti = 0;
    uint32_t fi = 0;
    bool packed = false;
  };
  std::vector<FieldCand> unpacked_cands;
  std::vector<FieldCand> packed_cands;
  for (uint32_t ti = 0; ti < ctx.analysis.types.size(); ++ti) {
    const TypeDefInfo& td = ctx.analysis.types[ti];
    if (td.kind != TypeDefKind::kStruct || td.is_shared) {
      continue;
    }
    const bool can_fresh = CanAllocStruct(ctx.analysis, ti);
    if (!can_fresh && !HasExistingRefSourceCached(ctx, ti)) {
      continue;
    }
    for (uint32_t fi = 0; fi < td.fields.size(); ++fi) {
      const ValueType ft = td.fields[fi].type;
      if (!IsValidStorageType(ctx.analysis, ft)) {
        continue;
      }
      if (ctx.analysis.IsSubtypeOf(ft.Unpacked(), type)) {
        const bool is_packed = ft.IsPacked();
        (is_packed ? packed_cands : unpacked_cands)
            .push_back(FieldCand{ti, fi, is_packed});
      }
    }
  }
  if (unpacked_cands.empty() && packed_cands.empty()) {
    return false;
  }
  // Balance packed and unpacked fields so packed `struct.get_s/u` is not
  // drowned out by `i32` fields.
  const bool pick_packed =
      !packed_cands.empty() && (unpacked_cands.empty() || ctx.rng.Coin());
  const FieldCand pick =
      ctx.rng.Pick(pick_packed ? packed_cands : unpacked_cands);
  const uint32_t get_op = pick.packed
                              ? (ctx.rng.Coin() ? kOpStructGetS : kOpStructGetU)
                              : kOpStructGet;
  const bool allow_null = ctx.rng.Chance(kSynthTrapGcNullChance());
  const bool can_fresh = CanAllocStruct(ctx.analysis, pick.ti);
  if (HasExistingRefSourceCached(ctx, pick.ti) &&
      (!can_fresh || ctx.rng.Chance(kSynthGcExistingRefChance()))) {
    const std::vector<RefSource> srcs =
        ExistingRefSources(ctx, ValueType::IndexedRef(pick.ti, true));
    if (!srcs.empty()) {
      const RefSource src = ctx.rng.Pick(srcs);
      auto emit_read = [&] {
        EmitRefSourceGet(ctx, src, out);
        AppendOpcode(ctx, get_op, out);
        EncodeU32Leb(pick.ti, out);
        EncodeU32Leb(pick.fi, out);
        return true;
      };
      if (!src.type.nullable || allow_null) {
        return emit_read();
      }
      if (EmitNullGuardedValue(
              ctx, src, type, out,
              [&] { return EmitValue(ctx, type, /*depth=*/0, out); },
              emit_read)) {
        return true;
      }
    }
  }

  RollbackGuard guard(ctx, out);
  if (!EmitFreshStruct(ctx, pick.ti, std::max(0, depth - 1), out)) {
    return false;
  }
  AppendOpcode(ctx, get_op, out);
  EncodeU32Leb(pick.ti, out);
  EncodeU32Leb(pick.fi, out);
  guard.Commit();
  return true;
}

bool EmitArrayGet(SynthContext& ctx, ValueType type, int depth,
                  std::vector<uint8_t>* out) {
  struct ArrayCand {
    uint32_t ti = 0;
    bool packed = false;
  };
  std::vector<ArrayCand> unpacked_cands;
  std::vector<ArrayCand> packed_cands;
  for (uint32_t ti = 0; ti < ctx.analysis.types.size(); ++ti) {
    if (!CanAllocArray(ctx.analysis, ti)) {
      continue;
    }
    const ValueType et = ctx.analysis.types[ti].element_type;
    if (ctx.analysis.IsSubtypeOf(et.Unpacked(), type)) {
      const bool is_packed = et.IsPacked();
      (is_packed ? packed_cands : unpacked_cands)
          .push_back(ArrayCand{ti, is_packed});
    }
  }
  if (unpacked_cands.empty() && packed_cands.empty()) {
    return false;
  }
  const bool pick_packed =
      !packed_cands.empty() && (unpacked_cands.empty() || ctx.rng.Coin());
  const ArrayCand pick =
      ctx.rng.Pick(pick_packed ? packed_cands : unpacked_cands);
  const uint32_t get_op = pick.packed
                              ? (ctx.rng.Coin() ? kOpArrayGetS : kOpArrayGetU)
                              : kOpArrayGet;
  const bool allow_null = ctx.rng.Chance(kSynthTrapGcNullChance());
  const bool allow_oob = ctx.rng.Chance(kSynthTrapGcOobChance());
  const std::vector<RefSource> srcs =
      ExistingRefSources(ctx, ValueType::IndexedRef(pick.ti, true));

  if (!srcs.empty() && ctx.rng.Chance(kSynthGcExistingRefChance())) {
    const RefSource src = ctx.rng.Pick(srcs);
    if ((allow_null || !src.type.nullable) && allow_oob) {
      EmitRefSourceGet(ctx, src, out);
      EmitLeafI32(ctx, out);
      AppendOpcode(ctx, get_op, out);
      EncodeU32Leb(pick.ti, out);
      return true;
    }
    std::vector<uint8_t> block_type;
    if (EncodeSingleResultBlockType(ctx.analysis, type, &block_type)) {
      auto emit_len_guarded_get = [&]() -> bool {
        EmitRefSourceGet(ctx, src, out);
        AppendOpcode(ctx, kOpArrayLen, out);
        AppendOpcode(ctx, kOpIf, out);
        out->insert(out->end(), block_type.begin(), block_type.end());
        EmitRefSourceGet(ctx, src, out);
        // Use a side-effect-free leaf index so `src` cannot change before the
        // second `array.len`.
        EmitLeafI32(ctx, out);
        EmitRefSourceGet(ctx, src, out);
        AppendOpcode(ctx, kOpArrayLen, out);
        AppendOpcode(ctx, kOpI32RemU, out);
        AppendOpcode(ctx, get_op, out);
        EncodeU32Leb(pick.ti, out);
        AppendOpcode(ctx, kOpElse, out);
        if (!EmitValue(ctx, type, /*depth=*/0, out)) {
          return false;
        }
        AppendOpcode(ctx, kOpEnd, out);
        return true;
      };
      if (!src.type.nullable) {
        RollbackGuard guard(ctx, out);
        if (emit_len_guarded_get()) {
          guard.Commit();
          return true;
        }
      } else if (EmitNullGuardedValue(
                     ctx, src, type, out,
                     [&] { return EmitValue(ctx, type, /*depth=*/0, out); },
                     emit_len_guarded_get)) {
        return true;
      }
    }
  }

  RollbackGuard guard(ctx, out);
  uint32_t known_len = 0;
  if (!EmitFreshArray(ctx, pick.ti, /*min_len=*/1, std::max(0, depth - 1), out,
                      &known_len)) {
    return false;
  }
  EmitBoundedFreshIndex(ctx, known_len, allow_oob, out);
  AppendOpcode(ctx, get_op, out);
  EncodeU32Leb(pick.ti, out);
  guard.Commit();
  return true;
}

bool EmitArrayLen(SynthContext& ctx, int depth, std::vector<uint8_t>* out) {
  std::vector<uint32_t> arrays;
  for (uint32_t ti = 0; ti < ctx.analysis.types.size(); ++ti) {
    if (CanAllocArray(ctx.analysis, ti)) {
      arrays.push_back(ti);
    }
  }
  const std::vector<RefSource> srcs = ExistingRefSources(
      ctx, ValueType::AbstractRef(ValueTypeKind::kArrayRef, true));
  if (arrays.empty() && srcs.empty()) {
    return false;
  }
  const bool allow_null = ctx.rng.Chance(kSynthTrapGcNullChance());
  if (!srcs.empty() &&
      (arrays.empty() || ctx.rng.Chance(kSynthGcExistingRefChance()))) {
    const RefSource src = ctx.rng.Pick(srcs);
    auto emit_len = [&] {
      EmitRefSourceGet(ctx, src, out);
      AppendOpcode(ctx, kOpArrayLen, out);
      return true;
    };
    if (!src.type.nullable || allow_null) {
      return emit_len();
    }
    if (EmitNullGuardedValue(
            ctx, src, ValueType::I32(), out,
            [&] {
              EmitI32Const(ctx, 0, out);
              return true;
            },
            emit_len)) {
      return true;
    }
  }
  if (arrays.empty()) {
    Fatal("EmitArrayLen: expected allocatable array");
  }
  RollbackGuard guard(ctx, out);
  if (!EmitFreshArray(ctx, ctx.rng.Pick(arrays), /*min_len=*/0,
                      std::max(0, depth - 1), out)) {
    return false;
  }
  AppendOpcode(ctx, kOpArrayLen, out);
  guard.Commit();
  return true;
}

bool EmitI31Get(SynthContext& ctx, int depth, std::vector<uint8_t>* out) {
  const uint32_t op = ctx.rng.Coin() ? kOpI31GetS : kOpI31GetU;
  const bool allow_null = ctx.rng.Chance(kSynthTrapGcNullChance());
  const std::vector<RefSource> srcs = ExistingRefSources(
      ctx, ValueType::AbstractRef(ValueTypeKind::kI31Ref, true));
  if (!srcs.empty() && ctx.rng.Chance(kSynthGcExistingRefChance())) {
    const RefSource src = ctx.rng.Pick(srcs);
    auto emit_get = [&] {
      EmitRefSourceGet(ctx, src, out);
      AppendOpcode(ctx, op, out);
      return true;
    };
    if (!src.type.nullable || allow_null) {
      return emit_get();
    }
    if (EmitNullGuardedValue(
            ctx, src, ValueType::I32(), out,
            [&] {
              EmitI32Const(ctx, 0, out);
              return true;
            },
            emit_get)) {
      return true;
    }
  }
  RollbackGuard guard(ctx, out);
  if (!EmitValue(ctx, ValueType::I32(), std::max(0, depth - 1), out)) {
    return false;
  }
  AppendOpcode(ctx, kOpRefI31, out);
  AppendOpcode(ctx, op, out);
  guard.Commit();
  return true;
}

bool EmitVoidStructSet(SynthContext& ctx, int depth,
                       std::vector<uint8_t>* out) {
  struct MutField {
    uint32_t ti = 0;
    uint32_t fi = 0;
    ValueType val_type;
    bool allow_existing = false;
  };
  std::vector<MutField> cands;
  for (uint32_t ti = 0; ti < ctx.analysis.types.size(); ++ti) {
    const TypeDefInfo& td = ctx.analysis.types[ti];
    if (td.kind != TypeDefKind::kStruct || td.is_shared) {
      continue;
    }
    const bool can_fresh = CanAllocStruct(ctx.analysis, ti);
    const bool has_existing =
        ctx.site_loop_depth == 0 && HasExistingRefSourceCached(ctx, ti);
    if (!can_fresh && !has_existing) {
      continue;
    }
    for (uint32_t fi = 0; fi < td.fields.size(); ++fi) {
      const StructFieldInfo& f = td.fields[fi];
      if (!f.mut || !IsValidStorageType(ctx.analysis, f.type)) {
        continue;
      }
      cands.push_back(MutField{ti, fi, f.type.Unpacked(), has_existing});
    }
  }
  if (cands.empty()) {
    return false;
  }
  const MutField pick = ctx.rng.Pick(cands);
  const int sub_depth = std::max(0, depth - 1);
  const bool allow_null = ctx.rng.Chance(kSynthTrapGcNullChance());

  if (pick.allow_existing && (!CanAllocStruct(ctx.analysis, pick.ti) ||
                              ctx.rng.Chance(kSynthGcExistingRefChance()))) {
    const std::vector<RefSource> srcs =
        ExistingRefSources(ctx, ValueType::IndexedRef(pick.ti, true));
    if (!srcs.empty()) {
      const RefSource src = ctx.rng.Pick(srcs);
      auto emit_set = [&]() -> bool {
        EmitRefSourceGet(ctx, src, out);
        if (!EmitValue(ctx, pick.val_type, sub_depth, out)) {
          return false;
        }
        AppendOpcode(ctx, kOpStructSet, out);
        EncodeU32Leb(pick.ti, out);
        EncodeU32Leb(pick.fi, out);
        return true;
      };
      if (!src.type.nullable || allow_null) {
        RollbackGuard guard(ctx, out);
        if (emit_set()) {
          guard.Commit();
          return true;
        }
      } else if (EmitNullGuardedVoid(ctx, src, out, emit_set)) {
        return true;
      }
    }
  }

  RollbackGuard guard(ctx, out);
  if (!EmitFreshStruct(ctx, pick.ti, sub_depth, out) ||
      !EmitValue(ctx, pick.val_type, sub_depth, out)) {
    return false;
  }
  AppendOpcode(ctx, kOpStructSet, out);
  EncodeU32Leb(pick.ti, out);
  EncodeU32Leb(pick.fi, out);
  guard.Commit();
  return true;
}

bool EmitVoidArraySet(SynthContext& ctx, int depth, std::vector<uint8_t>* out) {
  const std::vector<uint32_t> arrays = MutableArrays(ctx.analysis);
  if (arrays.empty()) {
    return false;
  }
  const uint32_t ti = ctx.rng.Pick(arrays);
  const ValueType val_type = ctx.analysis.types[ti].element_type.Unpacked();
  const int sub_depth = std::max(0, depth - 1);
  const bool allow_null = ctx.rng.Chance(kSynthTrapGcNullChance());
  const bool allow_oob = ctx.rng.Chance(kSynthTrapGcOobChance());

  if (ctx.site_loop_depth == 0 && HasExistingRefSourceCached(ctx, ti) &&
      ctx.rng.Chance(kSynthGcExistingRefChance())) {
    const std::vector<RefSource> srcs =
        ExistingRefSources(ctx, ValueType::IndexedRef(ti, true));
    if (!srcs.empty()) {
      const RefSource src = ctx.rng.Pick(srcs);
      if ((allow_null || !src.type.nullable) && allow_oob) {
        RollbackGuard guard(ctx, out);
        EmitRefSourceGet(ctx, src, out);
        EmitLeafI32(ctx, out);
        if (EmitValue(ctx, val_type, sub_depth, out)) {
          AppendOpcode(ctx, kOpArraySet, out);
          EncodeU32Leb(ti, out);
          guard.Commit();
          return true;
        }
      } else {
        std::vector<uint8_t> void_bt;
        if (EncodeBlockType(ValueType{ValueTypeKind::kVoid}, &void_bt)) {
          auto emit_len_guarded_set = [&]() -> bool {
            EmitRefSourceGet(ctx, src, out);
            AppendOpcode(ctx, kOpArrayLen, out);
            AppendOpcode(ctx, kOpIf, out);
            out->insert(out->end(), void_bt.begin(), void_bt.end());
            EmitRefSourceGet(ctx, src, out);
            EmitLeafI32(ctx, out);
            EmitRefSourceGet(ctx, src, out);
            AppendOpcode(ctx, kOpArrayLen, out);
            AppendOpcode(ctx, kOpI32RemU, out);
            if (!EmitValue(ctx, val_type, sub_depth, out)) {
              return false;
            }
            AppendOpcode(ctx, kOpArraySet, out);
            EncodeU32Leb(ti, out);
            AppendOpcode(ctx, kOpEnd, out);
            return true;
          };
          if (!src.type.nullable) {
            RollbackGuard guard(ctx, out);
            if (emit_len_guarded_set()) {
              guard.Commit();
              return true;
            }
          } else if (EmitNullGuardedVoid(ctx, src, out, emit_len_guarded_set)) {
            return true;
          }
        }
      }
    }
  }

  RollbackGuard guard(ctx, out);
  uint32_t known_len = 0;
  if (!EmitFreshArray(ctx, ti, /*min_len=*/1, sub_depth, out, &known_len)) {
    return false;
  }
  EmitBoundedFreshIndex(ctx, known_len, allow_oob, out);
  if (!EmitValue(ctx, val_type, sub_depth, out)) {
    return false;
  }
  AppendOpcode(ctx, kOpArraySet, out);
  EncodeU32Leb(ti, out);
  guard.Commit();
  return true;
}

bool EmitVoidArrayFill(SynthContext& ctx, int depth,
                       std::vector<uint8_t>* out) {
  const std::vector<uint32_t> arrays = MutableArrays(ctx.analysis);
  if (arrays.empty()) {
    return false;
  }
  const uint32_t ti = ctx.rng.Pick(arrays);
  const ValueType val_type = ctx.analysis.types[ti].element_type.Unpacked();
  const int sub_depth = std::max(0, depth - 1);
  const bool allow_null = ctx.rng.Chance(kSynthTrapGcNullChance());
  const bool allow_oob = ctx.rng.Chance(kSynthTrapGcOobChance());

  if (ctx.site_loop_depth == 0 && HasExistingRefSourceCached(ctx, ti) &&
      ctx.rng.Chance(kSynthGcExistingRefChance())) {
    const std::vector<RefSource> srcs =
        ExistingRefSources(ctx, ValueType::IndexedRef(ti, true));
    if (!srcs.empty()) {
      const RefSource src = ctx.rng.Pick(srcs);
      std::vector<uint8_t> void_bt;
      if (EncodeBlockType(ValueType{ValueTypeKind::kVoid}, &void_bt)) {
        auto emit_body = [&]() -> bool {
          if (!allow_oob) {
            EmitRefSourceGet(ctx, src, out);
            AppendOpcode(ctx, kOpArrayLen, out);
            AppendOpcode(ctx, kOpIf, out);
            out->insert(out->end(), void_bt.begin(), void_bt.end());
          }
          EmitRefSourceGet(ctx, src, out);
          EmitI32Const(ctx, 0, out);
          if (!EmitValue(ctx, val_type, sub_depth, out)) {
            return false;
          }
          EmitI32Const(
              ctx,
              allow_oob ? static_cast<int32_t>(ctx.rng.Index(ArrayMaxLen() + 1))
                        : 1,
              out);
          AppendOpcode(ctx, kOpArrayFill, out);
          EncodeU32Leb(ti, out);
          if (!allow_oob) {
            AppendOpcode(ctx, kOpEnd, out);
          }
          return true;
        };
        if (!src.type.nullable || allow_null) {
          RollbackGuard guard(ctx, out);
          if (emit_body()) {
            guard.Commit();
            return true;
          }
        } else if (EmitNullGuardedVoid(ctx, src, out, emit_body)) {
          return true;
        }
      }
    }
  }

  RollbackGuard guard(ctx, out);
  uint32_t known_len = 0;
  if (!EmitFreshArray(ctx, ti, /*min_len=*/1, sub_depth, out, &known_len)) {
    return false;
  }
  uint32_t offset = 0;
  uint32_t count = 0;
  if (allow_oob) {
    const uint32_t cap = ArrayMaxLen();
    offset = static_cast<uint32_t>(ctx.rng.Index(cap + 1));
    count = static_cast<uint32_t>(ctx.rng.Index(cap + 1));
  } else {
    offset = static_cast<uint32_t>(ctx.rng.Index(known_len));
    count = 1 + static_cast<uint32_t>(ctx.rng.Index(known_len - offset));
  }
  EmitI32Const(ctx, static_cast<int32_t>(offset), out);
  if (!EmitValue(ctx, val_type, sub_depth, out)) {
    return false;
  }
  EmitI32Const(ctx, static_cast<int32_t>(count), out);
  AppendOpcode(ctx, kOpArrayFill, out);
  EncodeU32Leb(ti, out);
  guard.Commit();
  return true;
}

bool EmitVoidArrayCopy(SynthContext& ctx, int depth,
                       std::vector<uint8_t>* out) {
  const std::vector<uint32_t> dst_cands = MutableArrays(ctx.analysis);
  if (dst_cands.empty()) {
    return false;
  }
  const uint32_t dst_ti = ctx.rng.Pick(dst_cands);
  const ValueType dst_et = ctx.analysis.types[dst_ti].element_type;
  std::vector<uint32_t> src_cands;
  for (uint32_t s = 0; s < ctx.analysis.types.size(); ++s) {
    if (CanAllocArray(ctx.analysis, s) &&
        ctx.analysis.IsSubtypeOf(ctx.analysis.types[s].element_type, dst_et)) {
      src_cands.push_back(s);
    }
  }
  if (src_cands.empty()) {
    Fatal("EmitVoidArrayCopy: expected at least one source array type");
  }
  const uint32_t src_ti = ctx.rng.Pick(src_cands);
  const int sub_depth = std::max(0, depth - 1);
  const bool allow_null = ctx.rng.Chance(kSynthTrapGcNullChance());
  const bool allow_oob = ctx.rng.Chance(kSynthTrapGcOobChance());

  if (ctx.site_loop_depth == 0 && HasExistingRefSourceCached(ctx, dst_ti) &&
      HasExistingRefSourceCached(ctx, src_ti) &&
      ctx.rng.Chance(kSynthGcExistingRefChance())) {
    const std::vector<RefSource> dst_srcs =
        ExistingRefSources(ctx, ValueType::IndexedRef(dst_ti, true));
    const std::vector<RefSource> src_srcs =
        ExistingRefSources(ctx, ValueType::IndexedRef(src_ti, true));
    if (!dst_srcs.empty() && !src_srcs.empty()) {
      const RefSource dst_ref = ctx.rng.Pick(dst_srcs);
      const RefSource src_ref = ctx.rng.Pick(src_srcs);
      std::vector<uint8_t> void_bt;
      if (EncodeBlockType(ValueType{ValueTypeKind::kVoid}, &void_bt)) {
        RollbackGuard guard(ctx, out);
        int open_ifs = 0;
        auto open_if = [&] {
          AppendOpcode(ctx, kOpIf, out);
          out->insert(out->end(), void_bt.begin(), void_bt.end());
          open_ifs++;
        };
        if (!allow_null && dst_ref.type.nullable) {
          EmitRefSourceGet(ctx, dst_ref, out);
          AppendOpcode(ctx, kOpRefIsNull, out);
          AppendOpcode(ctx, kOpI32Eqz, out);
          open_if();
        }
        if (!allow_null && src_ref.type.nullable) {
          EmitRefSourceGet(ctx, src_ref, out);
          AppendOpcode(ctx, kOpRefIsNull, out);
          AppendOpcode(ctx, kOpI32Eqz, out);
          open_if();
        }
        if (!allow_oob) {
          EmitRefSourceGet(ctx, dst_ref, out);
          AppendOpcode(ctx, kOpArrayLen, out);
          open_if();
          EmitRefSourceGet(ctx, src_ref, out);
          AppendOpcode(ctx, kOpArrayLen, out);
          open_if();
        }
        EmitRefSourceGet(ctx, dst_ref, out);
        EmitI32Const(ctx, 0, out);
        EmitRefSourceGet(ctx, src_ref, out);
        EmitI32Const(ctx, 0, out);
        EmitI32Const(
            ctx,
            allow_oob ? static_cast<int32_t>(ctx.rng.Index(ArrayMaxLen() + 1))
                      : 1,
            out);
        AppendOpcode(ctx, kOpArrayCopy, out);
        EncodeU32Leb(dst_ti, out);
        EncodeU32Leb(src_ti, out);
        for (int i = 0; i < open_ifs; ++i) {
          AppendOpcode(ctx, kOpEnd, out);
        }
        guard.Commit();
        return true;
      }
    }
  }

  RollbackGuard guard(ctx, out);
  uint32_t dst_len = 0;
  uint32_t src_len = 0;
  if (!EmitFreshArray(ctx, dst_ti, /*min_len=*/1, sub_depth, out, &dst_len)) {
    return false;
  }
  // Emit `dst_offset`, then allocate `src`, then compute bounded `src_offset`
  // and `count` using the smaller of `dst_len - dst_off` and `src_len`.
  uint32_t dst_off = 0;
  if (allow_oob) {
    const uint32_t cap = ArrayMaxLen();
    dst_off = static_cast<uint32_t>(ctx.rng.Index(cap + 1));
  } else {
    dst_off = static_cast<uint32_t>(ctx.rng.Index(dst_len));
  }
  EmitI32Const(ctx, static_cast<int32_t>(dst_off), out);
  if (!EmitFreshArray(ctx, src_ti, /*min_len=*/1, sub_depth, out, &src_len)) {
    return false;
  }
  uint32_t src_off = 0;
  uint32_t count = 0;
  if (allow_oob) {
    const uint32_t cap = ArrayMaxLen();
    src_off = static_cast<uint32_t>(ctx.rng.Index(cap + 1));
    count = static_cast<uint32_t>(ctx.rng.Index(cap + 1));
  } else {
    src_off = static_cast<uint32_t>(ctx.rng.Index(src_len));
    const uint32_t max_copy = std::min(dst_len - dst_off, src_len - src_off);
    count = 1 + static_cast<uint32_t>(ctx.rng.Index(max_copy));
  }
  EmitI32Const(ctx, static_cast<int32_t>(src_off), out);
  EmitI32Const(ctx, static_cast<int32_t>(count), out);
  AppendOpcode(ctx, kOpArrayCopy, out);
  EncodeU32Leb(dst_ti, out);
  EncodeU32Leb(src_ti, out);
  guard.Commit();
  return true;
}

}  // namespace

bool IsValidStorageType(const ModuleAnalysis& analysis, ValueType storage) {
  if (storage.kind == ValueTypeKind::kF16 && !analysis.fp16_enabled) {
    return false;
  }
  return storage.kind != ValueTypeKind::kVoid &&
         storage.kind != ValueTypeKind::kTop &&
         storage.kind != ValueTypeKind::kBottom;
}

bool IsBottomRef(ValueType t) {
  return t.kind == ValueTypeKind::kNoneRef ||
         t.kind == ValueTypeKind::kNoFuncRef ||
         t.kind == ValueTypeKind::kNoExternRef ||
         t.kind == ValueTypeKind::kNoExnRef ||
         t.kind == ValueTypeKind::kNoContRef ||
         t.kind == ValueTypeKind::kNoWaitqueueRef;
}

bool CanAllocStruct(const ModuleAnalysis& analysis, uint32_t ti) {
  if (ti >= analysis.types.size()) {
    return false;
  }
  const TypeDefInfo& td = analysis.types[ti];
  if (td.kind != TypeDefKind::kStruct || td.is_shared || td.has_descriptor) {
    return false;
  }
  for (const StructFieldInfo& f : td.fields) {
    if (!IsValidStorageType(analysis, f.type)) {
      return false;
    }
  }
  return true;
}

bool CanAllocArray(const ModuleAnalysis& analysis, uint32_t ti) {
  if (ti >= analysis.types.size()) {
    return false;
  }
  const TypeDefInfo& td = analysis.types[ti];
  return td.kind == TypeDefKind::kArray && !td.is_shared &&
         IsValidStorageType(analysis, td.element_type);
}

bool CanDefaultAllocStruct(const ModuleAnalysis& analysis, uint32_t ti) {
  if (!CanAllocStruct(analysis, ti)) {
    return false;
  }
  for (const StructFieldInfo& f : analysis.types[ti].fields) {
    if (!f.type.IsDefaultable()) {
      return false;
    }
  }
  return true;
}

std::vector<RefSource> ExistingRefSources(const SynthContext& ctx,
                                          ValueType target_type) {
  std::vector<RefSource> out;
  const uint32_t num_locals = ctx.fn.NumLocals();
  for (uint32_t i = 0; i < num_locals; ++i) {
    const ValueType lt = ctx.fn.LocalType(i);
    if (i >= ctx.fn.params.size() && !lt.IsDefaultable()) {
      continue;
    }
    if (ctx.analysis.IsSubtypeOf(lt, target_type)) {
      out.push_back(RefSource{false, i, lt});
    }
  }
  for (uint32_t i = 0; i < ctx.analysis.globals.size(); ++i) {
    const ValueType gt = ctx.analysis.globals[i].type;
    if (ctx.analysis.IsSubtypeOf(gt, target_type)) {
      out.push_back(RefSource{true, i, gt});
    }
  }
  return out;
}

bool HasExistingRefSourceCached(const SynthContext& ctx, uint32_t ti) {
  const ModuleAnalysis& analysis = ctx.analysis;
  if (ti >= analysis.types.size()) {
    return false;
  }
  const TypeDefInfo& td = analysis.types[ti];
  if (td.is_shared || td.kind == TypeDefKind::kCont) {
    return false;
  }
  SynthCache& cache = EnsureSynthCache(ctx);
  if (!cache.has_existing_indexed_refs) {
    cache.has_existing_indexed_refs = true;
    const size_t num_types = analysis.types.size();
    std::vector<uint8_t> visited(num_types, 0);
    auto record_type = [&](ValueType t) {
      if (!t.IsRef() || t.shared) {
        return;
      }
      if (t.kind == ValueTypeKind::kNoneRef) {
        cache.has_none_ref = true;
        return;
      }
      if (t.kind == ValueTypeKind::kNoFuncRef) {
        cache.has_nofunc_ref = true;
        return;
      }
      if (t.IsIndexedRef() && t.type_index < num_types) {
        uint32_t cur = t.type_index;
        while (cur < num_types && visited[cur] == 0) {
          visited[cur] = 1;
          cache.existing_ref_canon_ids.insert(analysis.types[cur].canonical_id);
          cur = analysis.types[cur].supertype;
        }
      }
    };
    const uint32_t num_locals = ctx.fn.NumLocals();
    for (uint32_t i = 0; i < num_locals; ++i) {
      const ValueType lt = ctx.fn.LocalType(i);
      if (i >= ctx.fn.params.size() && !lt.IsDefaultable()) {
        continue;
      }
      record_type(lt);
    }
    for (const GlobalInfo& g : analysis.globals) {
      record_type(g.type);
    }
  }
  if (td.kind == TypeDefKind::kFunction) {
    return cache.has_nofunc_ref ||
           cache.existing_ref_canon_ids.contains(td.canonical_id);
  }
  return cache.has_none_ref ||
         cache.existing_ref_canon_ids.contains(td.canonical_id);
}

void EmitRefSourceGet(SynthContext& ctx, const RefSource& src,
                      std::vector<uint8_t>* out) {
  AppendOpcode(ctx, src.is_global ? kOpGlobalGet : kOpLocalGet, out);
  EncodeU32Leb(src.index, out);
}

bool EmitFreshStruct(SynthContext& ctx, uint32_t ti, int depth,
                     std::vector<uint8_t>* out) {
  if (!CanAllocStruct(ctx.analysis, ti)) {
    return false;
  }
  const TypeDefInfo& td = ctx.analysis.types[ti];
  const bool can_default = CanDefaultAllocStruct(ctx.analysis, ti);
  const bool can_new =
      td.fields.size() <=
      static_cast<size_t>(std::max(0, kSynthGcMaxStructFields.AsInt()));
  if (!can_default && !can_new) {
    return false;
  }

  auto try_new = [&]() -> bool {
    RollbackGuard guard(ctx, out);
    const int sub_depth = std::max(0, depth - 1);
    for (const StructFieldInfo& f : td.fields) {
      if (!EmitValue(ctx, f.type.Unpacked(), sub_depth, out)) {
        return false;
      }
    }
    AppendOpcode(ctx, kOpStructNew, out);
    EncodeU32Leb(ti, out);
    guard.Commit();
    return true;
  };
  auto emit_default = [&]() -> bool {
    AppendOpcode(ctx, kOpStructNewDefault, out);
    EncodeU32Leb(ti, out);
    return true;
  };

  if (can_new && (!can_default || ctx.rng.Coin())) {
    if (try_new()) {
      return true;
    }
    return can_default && emit_default();
  }
  return emit_default();
}

bool EmitFreshArray(SynthContext& ctx, uint32_t ti, uint32_t min_len, int depth,
                    std::vector<uint8_t>* out, uint32_t* out_len) {
  if (!CanAllocArray(ctx.analysis, ti)) {
    return false;
  }
  const TypeDefInfo& td = ctx.analysis.types[ti];
  const uint32_t max_len = std::max<uint32_t>(
      min_len, static_cast<uint32_t>(std::max(1, kSynthGcArrayMaxLen.AsInt())));
  const uint32_t fixed_max =
      static_cast<uint32_t>(std::max(0, kSynthGcArrayFixedMaxLen.AsInt()));

  enum class ArrayAllocKind : uint8_t { kNew, kNewDefault, kNewFixed };
  std::vector<ArrayAllocKind> kinds = {ArrayAllocKind::kNew};
  if (td.element_type.IsDefaultable()) {
    kinds.push_back(ArrayAllocKind::kNewDefault);
  }
  if (fixed_max >= min_len) {
    kinds.push_back(ArrayAllocKind::kNewFixed);
  }

  const int sub_depth = std::max(0, depth - 1);
  while (!kinds.empty()) {
    const size_t pick = ctx.rng.Index(kinds.size());
    const ArrayAllocKind chosen = kinds[pick];
    bool ok = false;
    uint32_t len = 0;
    RollbackGuard guard(ctx, out);
    switch (chosen) {
      case ArrayAllocKind::kNew: {
        len = min_len +
              static_cast<uint32_t>(ctx.rng.Index(max_len - min_len + 1));
        if (EmitValue(ctx, td.element_type.Unpacked(), sub_depth, out)) {
          EmitI32Const(ctx, static_cast<int32_t>(len), out);
          AppendOpcode(ctx, kOpArrayNew, out);
          EncodeU32Leb(ti, out);
          ok = true;
        }
        break;
      }
      case ArrayAllocKind::kNewDefault: {
        len = min_len +
              static_cast<uint32_t>(ctx.rng.Index(max_len - min_len + 1));
        EmitI32Const(ctx, static_cast<int32_t>(len), out);
        AppendOpcode(ctx, kOpArrayNewDefault, out);
        EncodeU32Leb(ti, out);
        ok = true;
        break;
      }
      case ArrayAllocKind::kNewFixed: {
        len = min_len +
              static_cast<uint32_t>(ctx.rng.Index(fixed_max - min_len + 1));
        bool elems_ok = true;
        for (uint32_t i = 0; i < len; ++i) {
          if (!EmitValue(ctx, td.element_type.Unpacked(), sub_depth, out)) {
            elems_ok = false;
            break;
          }
        }
        if (elems_ok) {
          AppendOpcode(ctx, kOpArrayNewFixed, out);
          EncodeU32Leb(ti, out);
          EncodeU32Leb(len, out);
          ok = true;
        }
        break;
      }
    }
    if (ok) {
      guard.Commit();
      if (out_len != nullptr) {
        *out_len = len;
      }
      return true;
    }
    kinds.erase(kinds.begin() + static_cast<ptrdiff_t>(pick));
  }
  return false;
}

std::vector<uint32_t> MatchingDeclaredFuncRefs(const ModuleAnalysis& analysis,
                                               ValueType type) {
  std::vector<uint32_t> out;
  if (!type.IsRef() || type.shared || type.exact) {
    return out;
  }
  for (uint32_t fi : analysis.declared_func_refs) {
    if (fi >= analysis.function_sig_indices.size()) {
      continue;
    }
    const ValueType fn_ref =
        ValueType::IndexedRef(analysis.function_sig_indices[fi], false);
    if (analysis.IsSubtypeOf(fn_ref, type)) {
      out.push_back(fi);
    }
  }
  return out;
}

// Returns strict supertypes of `type` in the same reference hierarchy, keeping
// `type.nullable`.
std::vector<ValueType> StrictSupertypesOf(const ModuleAnalysis& analysis,
                                          ValueType type) {
  std::vector<ValueType> sups;
  if (!analysis.IsClassifiableRef(type) || IsBottomRef(type)) {
    return sups;
  }
  const bool n = type.nullable;
  if (type.IsIndexedRef()) {
    uint32_t cur = analysis.types[type.type_index].supertype;
    for (size_t step = 0;
         step < analysis.types.size() && cur < analysis.types.size(); ++step) {
      sups.push_back(ValueType::IndexedRef(cur, n));
      cur = analysis.types[cur].supertype;
    }
    const TypeDefKind dk = analysis.types[type.type_index].kind;
    if (dk == TypeDefKind::kStruct) {
      sups.push_back(ValueType::AbstractRef(ValueTypeKind::kStructRef, n));
      sups.push_back(ValueType::AbstractRef(ValueTypeKind::kEqRef, n));
      sups.push_back(ValueType::AbstractRef(ValueTypeKind::kAnyRef, n));
    } else if (dk == TypeDefKind::kArray) {
      sups.push_back(ValueType::AbstractRef(ValueTypeKind::kArrayRef, n));
      sups.push_back(ValueType::AbstractRef(ValueTypeKind::kEqRef, n));
      sups.push_back(ValueType::AbstractRef(ValueTypeKind::kAnyRef, n));
    } else if (dk == TypeDefKind::kFunction) {
      sups.push_back(ValueType::AbstractRef(ValueTypeKind::kFuncRef, n));
    }
    return sups;
  }
  switch (type.kind) {
    case ValueTypeKind::kI31Ref:
    case ValueTypeKind::kStructRef:
    case ValueTypeKind::kArrayRef:
      sups.push_back(ValueType::AbstractRef(ValueTypeKind::kEqRef, n));
      sups.push_back(ValueType::AbstractRef(ValueTypeKind::kAnyRef, n));
      break;
    case ValueTypeKind::kEqRef:
      sups.push_back(ValueType::AbstractRef(ValueTypeKind::kAnyRef, n));
      break;
    default:
      break;
  }
  return sups;
}

bool EmitZeroDepthGcLeaf(SynthContext& ctx, ValueType type,
                         std::vector<uint8_t>* out) {
  if (!type.IsRef() || type.shared || type.exact) {
    return false;
  }
  enum class GcLeafKind : uint8_t {
    kStructDefault,
    kArrayDefault,
    kArrayEmptyFixed,
    kI31,
    kExternFromI31,
    kAnyFromExtern,
  };

  std::vector<uint32_t> default_structs;
  std::vector<uint32_t> default_arrays;
  std::vector<uint32_t> any_arrays;
  for (uint32_t ti = 0; ti < ctx.analysis.types.size(); ++ti) {
    if (!ctx.analysis.IsSubtypeOf(ValueType::IndexedRef(ti, false), type)) {
      continue;
    }
    if (CanDefaultAllocStruct(ctx.analysis, ti)) {
      default_structs.push_back(ti);
    } else if (CanAllocArray(ctx.analysis, ti)) {
      any_arrays.push_back(ti);
      if (ctx.analysis.types[ti].element_type.IsDefaultable()) {
        default_arrays.push_back(ti);
      }
    }
  }

  std::vector<GcLeafKind> cands;
  if (!default_structs.empty()) {
    cands.push_back(GcLeafKind::kStructDefault);
  }
  if (!default_arrays.empty()) {
    cands.push_back(GcLeafKind::kArrayDefault);
  }
  if (!any_arrays.empty()) {
    cands.push_back(GcLeafKind::kArrayEmptyFixed);
  }
  if (ctx.analysis.IsSubtypeOf(
          ValueType::AbstractRef(ValueTypeKind::kI31Ref, false), type)) {
    cands.push_back(GcLeafKind::kI31);
  }
  if (type.kind == ValueTypeKind::kExternRef) {
    cands.push_back(GcLeafKind::kExternFromI31);
  }
  if (type.kind == ValueTypeKind::kAnyRef) {
    cands.push_back(GcLeafKind::kAnyFromExtern);
  }
  if (cands.empty()) {
    return false;
  }

  const GcLeafKind chosen = ctx.rng.Pick(cands);
  switch (chosen) {
    case GcLeafKind::kStructDefault: {
      const uint32_t ti = ctx.rng.Pick(default_structs);
      AppendOpcode(ctx, kOpStructNewDefault, out);
      EncodeU32Leb(ti, out);
      return true;
    }
    case GcLeafKind::kArrayDefault: {
      const uint32_t ti = ctx.rng.Pick(default_arrays);
      const int32_t len =
          static_cast<int32_t>(ctx.rng.Index(ArrayMaxLen() + 1));
      EmitI32Const(ctx, len, out);
      AppendOpcode(ctx, kOpArrayNewDefault, out);
      EncodeU32Leb(ti, out);
      return true;
    }
    case GcLeafKind::kArrayEmptyFixed: {
      const uint32_t ti = ctx.rng.Pick(any_arrays);
      AppendOpcode(ctx, kOpArrayNewFixed, out);
      EncodeU32Leb(ti, out);
      EncodeU32Leb(0, out);
      return true;
    }
    case GcLeafKind::kI31: {
      EmitConst(ctx, ValueType::I32(), out);
      AppendOpcode(ctx, kOpRefI31, out);
      return true;
    }
    case GcLeafKind::kExternFromI31: {
      EmitConst(ctx, ValueType::I32(), out);
      AppendOpcode(ctx, kOpRefI31, out);
      AppendOpcode(ctx, kOpExternConvertAny, out);
      return true;
    }
    case GcLeafKind::kAnyFromExtern: {
      const std::vector<RefSource> ext_srcs = ExistingRefSources(
          ctx,
          ValueType::AbstractRef(ValueTypeKind::kExternRef, type.nullable));
      if (!ext_srcs.empty() && ctx.rng.Coin()) {
        EmitRefSourceGet(ctx, ctx.rng.Pick(ext_srcs), out);
      } else if (type.nullable && ctx.rng.Coin()) {
        std::vector<uint8_t> ht;
        EncodeHeapType(ValueType::AbstractRef(ValueTypeKind::kExternRef, true),
                       &ht);
        AppendOpcode(ctx, kOpRefNull, out);
        out->insert(out->end(), ht.begin(), ht.end());
      } else {
        EmitConst(ctx, ValueType::I32(), out);
        AppendOpcode(ctx, kOpRefI31, out);
        AppendOpcode(ctx, kOpExternConvertAny, out);
      }
      AppendOpcode(ctx, kOpAnyConvertExtern, out);
      return true;
    }
  }
  return false;
}

bool HasZeroDepthGcLeaf(const ModuleAnalysis& analysis, ValueType type) {
  if (!type.IsRef() || type.shared || type.exact) {
    return false;
  }
  if (analysis.IsSubtypeOf(
          ValueType::AbstractRef(ValueTypeKind::kI31Ref, false), type)) {
    return true;
  }
  if (type.kind == ValueTypeKind::kExternRef) {
    return true;
  }
  for (uint32_t ti = 0; ti < analysis.types.size(); ++ti) {
    if (!analysis.IsSubtypeOf(ValueType::IndexedRef(ti, false), type)) {
      continue;
    }
    if (CanDefaultAllocStruct(analysis, ti) || CanAllocArray(analysis, ti)) {
      return true;
    }
  }
  return false;
}

bool EmitInnerGcAlloc(SynthContext& ctx, ValueType type, int depth,
                      std::vector<uint8_t>* out) {
  if (!type.IsRef() || type.shared || type.exact) {
    return false;
  }
  std::vector<uint32_t> structs;
  std::vector<uint32_t> arrays;
  for (uint32_t ti = 0; ti < ctx.analysis.types.size(); ++ti) {
    if (!ctx.analysis.IsSubtypeOf(ValueType::IndexedRef(ti, false), type)) {
      continue;
    }
    if (CanAllocStruct(ctx.analysis, ti)) {
      structs.push_back(ti);
    } else if (CanAllocArray(ctx.analysis, ti)) {
      arrays.push_back(ti);
    }
  }
  if (structs.empty() && arrays.empty()) {
    return false;
  }
  const bool try_struct =
      !structs.empty() && (arrays.empty() || ctx.rng.Coin());
  if (try_struct) {
    if (EmitFreshStruct(ctx, ctx.rng.Pick(structs), depth, out)) {
      return true;
    }
    return !arrays.empty() &&
           EmitFreshArray(ctx, ctx.rng.Pick(arrays), /*min_len=*/0, depth, out);
  }
  if (EmitFreshArray(ctx, ctx.rng.Pick(arrays), /*min_len=*/0, depth, out)) {
    return true;
  }
  return !structs.empty() &&
         EmitFreshStruct(ctx, ctx.rng.Pick(structs), depth, out);
}

bool EmitInnerGcI31(SynthContext& ctx, ValueType type, int depth,
                    std::vector<uint8_t>* out) {
  if (!ctx.analysis.IsSubtypeOf(
          ValueType::AbstractRef(ValueTypeKind::kI31Ref, false), type)) {
    return false;
  }
  RollbackGuard guard(ctx, out);
  if (!EmitValue(ctx, ValueType::I32(), std::max(0, depth - 1), out)) {
    return false;
  }
  AppendOpcode(ctx, kOpRefI31, out);
  guard.Commit();
  return true;
}

bool EmitInnerGcConvert(SynthContext& ctx, ValueType type, int depth,
                        std::vector<uint8_t>* out) {
  if (type.shared || type.exact) {
    return false;
  }
  const int sub_depth = std::max(0, depth - 1);
  if (type.kind == ValueTypeKind::kAnyRef) {
    const ValueType src =
        ValueType::AbstractRef(ValueTypeKind::kExternRef, type.nullable);
    RollbackGuard guard(ctx, out);
    if (!EmitValue(ctx, src, sub_depth, out)) {
      return false;
    }
    AppendOpcode(ctx, kOpAnyConvertExtern, out);
    guard.Commit();
    return true;
  }
  if (type.kind == ValueTypeKind::kExternRef) {
    const ValueType src =
        ValueType::AbstractRef(ValueTypeKind::kAnyRef, type.nullable);
    RollbackGuard guard(ctx, out);
    if (!EmitValue(ctx, src, sub_depth, out)) {
      return false;
    }
    AppendOpcode(ctx, kOpExternConvertAny, out);
    guard.Commit();
    return true;
  }
  return false;
}

bool EmitInnerGcCast(SynthContext& ctx, ValueType type, int depth,
                     std::vector<uint8_t>* out) {
  std::vector<uint8_t> heap_bytes;
  if (!ctx.analysis.IsClassifiableRef(type) || IsBottomRef(type) ||
      !EncodeHeapType(type, &heap_bytes)) {
    return false;
  }
  const bool cast_null = type.nullable && ctx.rng.Coin();
  const uint32_t cast_op = cast_null ? kOpRefCastNull : kOpRefCast;
  const int sub_depth = std::max(0, depth - 1);
  const bool allow_trap = ctx.rng.Chance(kSynthTrapGcCastChance());

  ValueType src_type = type;
  src_type.nullable = cast_null;
  const std::vector<ValueType> sups =
      StrictSupertypesOf(ctx.analysis, src_type);

  RollbackGuard guard(ctx, out);
  if (allow_trap && !sups.empty()) {
    // Downcast from a wider supertype in the same hierarchy (can trap).
    ValueType wide = ctx.rng.Pick(sups);
    wide.nullable = true;
    if (!EmitValue(ctx, wide, sub_depth, out)) {
      return false;
    }
    AppendOpcode(ctx, cast_op, out);
    out->insert(out->end(), heap_bytes.begin(), heap_bytes.end());
    guard.Commit();
    return true;
  }

  // Safe cast: emit a value that satisfies the target, optionally upcasting
  // to a supertype first so the cast executes a non-trivial runtime check.
  if (!EmitValue(ctx, src_type, sub_depth, out)) {
    return false;
  }
  if (!sups.empty() && ctx.rng.Coin()) {
    const ValueType sup = ctx.rng.Pick(sups);
    std::vector<uint8_t> sup_bytes;
    if (EncodeHeapType(sup, &sup_bytes)) {
      AppendOpcode(ctx, cast_op, out);
      out->insert(out->end(), sup_bytes.begin(), sup_bytes.end());
    }
  }
  AppendOpcode(ctx, cast_op, out);
  out->insert(out->end(), heap_bytes.begin(), heap_bytes.end());
  guard.Commit();
  return true;
}

bool EmitInnerGcNonNull(SynthContext& ctx, ValueType type, int depth,
                        std::vector<uint8_t>* out) {
  if (!type.IsRef() || type.shared || type.exact || IsBottomRef(type)) {
    return false;
  }
  const int sub_depth = std::max(0, depth - 1);
  const bool allow_trap = ctx.rng.Chance(kSynthTrapGcNullChance());

  // When safe, try guarding an existing nullable ref local or global.
  if (!allow_trap && ctx.rng.Chance(kSynthGcExistingRefChance())) {
    ValueType nl_type = type;
    nl_type.nullable = true;
    std::vector<RefSource> nullable_srcs;
    for (const RefSource& src : ExistingRefSources(ctx, nl_type)) {
      if (src.type.nullable) {
        nullable_srcs.push_back(src);
      }
    }
    if (!nullable_srcs.empty()) {
      const RefSource src = ctx.rng.Pick(nullable_srcs);
      if (EmitNullGuardedValue(
              ctx, src, type, out,
              [&] { return EmitValue(ctx, type, /*depth=*/0, out); },
              [&] {
                EmitRefSourceGet(ctx, src, out);
                AppendOpcode(ctx, kOpRefAsNonNull, out);
                return true;
              })) {
        return true;
      }
    }
  }

  ValueType operand_type = type;
  operand_type.nullable = allow_trap;
  RollbackGuard guard(ctx, out);
  if (!EmitValue(ctx, operand_type, sub_depth, out)) {
    return false;
  }
  AppendOpcode(ctx, kOpRefAsNonNull, out);
  guard.Commit();
  return true;
}

bool HasAnyGcGet(const SynthContext& ctx, ValueType type) {
  if (type == ValueType::I32()) {
    return true;
  }
  for (uint32_t ti = 0; ti < ctx.analysis.types.size(); ++ti) {
    const TypeDefInfo& td = ctx.analysis.types[ti];
    if (td.is_shared) {
      continue;
    }
    if (td.kind == TypeDefKind::kStruct) {
      if (!CanAllocStruct(ctx.analysis, ti) &&
          !HasExistingRefSourceCached(ctx, ti)) {
        continue;
      }
      for (const StructFieldInfo& f : td.fields) {
        if (IsValidStorageType(ctx.analysis, f.type) &&
            ctx.analysis.IsSubtypeOf(f.type.Unpacked(), type)) {
          return true;
        }
      }
    } else if (td.kind == TypeDefKind::kArray &&
               CanAllocArray(ctx.analysis, ti) &&
               ctx.analysis.IsSubtypeOf(td.element_type.Unpacked(), type)) {
      return true;
    }
  }
  return false;
}

bool EmitInnerGcGet(SynthContext& ctx, ValueType type, int depth,
                    std::vector<uint8_t>* out) {
  enum class GetKind : uint8_t { kStructGet, kArrayGet, kArrayLen, kI31Get };
  std::vector<GetKind> kinds = {GetKind::kStructGet, GetKind::kArrayGet};
  if (type == ValueType::I32()) {
    kinds.push_back(GetKind::kArrayLen);
    kinds.push_back(GetKind::kI31Get);
  }
  while (!kinds.empty()) {
    const size_t pick = ctx.rng.Index(kinds.size());
    const GetKind chosen = kinds[pick];
    bool ok = false;
    switch (chosen) {
      case GetKind::kStructGet:
        ok = EmitStructGet(ctx, type, depth, out);
        break;
      case GetKind::kArrayGet:
        ok = EmitArrayGet(ctx, type, depth, out);
        break;
      case GetKind::kArrayLen:
        ok = EmitArrayLen(ctx, depth, out);
        break;
      case GetKind::kI31Get:
        ok = EmitI31Get(ctx, depth, out);
        break;
    }
    if (ok) {
      return true;
    }
    kinds.erase(kinds.begin() + static_cast<ptrdiff_t>(pick));
  }
  return false;
}

bool EmitInnerGcTest(SynthContext& ctx, int depth, std::vector<uint8_t>* out) {
  enum class TestKind : uint8_t { kRefTest, kRefEq, kRefIsNull };
  std::vector<TestKind> kinds = {TestKind::kRefTest, TestKind::kRefEq,
                                 TestKind::kRefIsNull};
  const int sub_depth = std::max(0, depth - 1);

  while (!kinds.empty()) {
    const size_t pick = ctx.rng.Index(kinds.size());
    const TestKind chosen = kinds[pick];
    bool ok = false;
    RollbackGuard guard(ctx, out);
    switch (chosen) {
      case TestKind::kRefTest: {
        std::vector<ValueType> targets = {
            ValueType::AbstractRef(ValueTypeKind::kI31Ref, false),
            ValueType::AbstractRef(ValueTypeKind::kStructRef, false),
            ValueType::AbstractRef(ValueTypeKind::kArrayRef, false),
            ValueType::AbstractRef(ValueTypeKind::kEqRef, false),
            ValueType::AbstractRef(ValueTypeKind::kAnyRef, false),
            ValueType::AbstractRef(ValueTypeKind::kExternRef, false),
        };
        if (!ctx.analysis.declared_func_refs.empty()) {
          targets.push_back(
              ValueType::AbstractRef(ValueTypeKind::kFuncRef, false));
        }
        std::vector<uint32_t> concrete;
        for (uint32_t ti = 0; ti < ctx.analysis.types.size(); ++ti) {
          const TypeDefInfo& td = ctx.analysis.types[ti];
          if (!td.is_shared && td.kind != TypeDefKind::kCont) {
            concrete.push_back(ti);
          }
        }
        if (!concrete.empty()) {
          targets.push_back(
              ValueType::IndexedRef(ctx.rng.Pick(concrete), false));
        }
        const ValueType target = ctx.rng.Pick(targets);
        std::vector<uint8_t> heap_bytes;
        if (!EncodeHeapType(target, &heap_bytes)) {
          break;
        }
        const std::optional<ValueType> top =
            TopOfHierarchy(ctx.analysis, target);
        if (!top.has_value()) {
          break;
        }
        const std::vector<RefSource> srcs = ExistingRefSources(ctx, *top);
        bool emitted_operand = false;
        if (!srcs.empty() && ctx.rng.Chance(kSynthGcExistingRefChance())) {
          EmitRefSourceGet(ctx, ctx.rng.Pick(srcs), out);
          emitted_operand = true;
        } else {
          emitted_operand = EmitValue(ctx, *top, sub_depth, out);
        }
        if (emitted_operand) {
          AppendOpcode(ctx, ctx.rng.Coin() ? kOpRefTest : kOpRefTestNull, out);
          out->insert(out->end(), heap_bytes.begin(), heap_bytes.end());
          ok = true;
        }
        break;
      }
      case TestKind::kRefEq: {
        const ValueType eq =
            ValueType::AbstractRef(ValueTypeKind::kEqRef, true);
        const std::vector<RefSource> srcs = ExistingRefSources(ctx, eq);
        auto emit_eq_val = [&]() -> bool {
          if (!srcs.empty() && ctx.rng.Chance(kSynthGcExistingRefChance())) {
            EmitRefSourceGet(ctx, ctx.rng.Pick(srcs), out);
            return true;
          }
          return EmitValue(ctx, eq, sub_depth, out);
        };
        if (emit_eq_val() && emit_eq_val()) {
          AppendOpcode(ctx, kOpRefEq, out);
          ok = true;
        }
        break;
      }
      case TestKind::kRefIsNull: {
        std::vector<RefSource> all_refs;
        for (uint32_t i = 0; i < ctx.fn.NumLocals(); ++i) {
          const ValueType lt = ctx.fn.LocalType(i);
          if (!lt.IsRef() || lt.shared) {
            continue;
          }
          if (i >= ctx.fn.params.size() && !lt.IsDefaultable()) {
            continue;
          }
          all_refs.push_back(RefSource{false, i, lt});
        }
        for (uint32_t i = 0; i < ctx.analysis.globals.size(); ++i) {
          const ValueType gt = ctx.analysis.globals[i].type;
          if (gt.IsRef() && !gt.shared) {
            all_refs.push_back(RefSource{true, i, gt});
          }
        }
        bool emitted_operand = false;
        if (!all_refs.empty() && ctx.rng.Chance(kSynthGcExistingRefChance())) {
          EmitRefSourceGet(ctx, ctx.rng.Pick(all_refs), out);
          emitted_operand = true;
        } else {
          const std::array<ValueType, 4> ref_types = {
              ValueType::AbstractRef(ValueTypeKind::kAnyRef, true),
              ValueType::AbstractRef(ValueTypeKind::kEqRef, true),
              ValueType::AbstractRef(ValueTypeKind::kExternRef, true),
              ValueType::AbstractRef(ValueTypeKind::kFuncRef, true),
          };
          emitted_operand =
              EmitValue(ctx, ref_types[ctx.rng.Index(4)], sub_depth, out);
        }
        if (emitted_operand) {
          AppendOpcode(ctx, kOpRefIsNull, out);
          ok = true;
        }
        break;
      }
    }
    if (ok) {
      guard.Commit();
      return true;
    }
    kinds.erase(kinds.begin() + static_cast<ptrdiff_t>(pick));
  }
  return false;
}

bool HasMutableStructField(const SynthContext& ctx) {
  SynthCache& cache = EnsureSynthCache(ctx);
  if (!cache.has_mutable_struct_field_computed) {
    cache.has_mutable_struct_field_computed = true;
    for (uint32_t ti = 0; ti < ctx.analysis.types.size(); ++ti) {
      const TypeDefInfo& td = ctx.analysis.types[ti];
      if (td.kind != TypeDefKind::kStruct || td.is_shared) {
        continue;
      }
      const bool can_fresh = CanAllocStruct(ctx.analysis, ti);
      const bool has_existing = HasExistingRefSourceCached(ctx, ti);
      if (!can_fresh && !has_existing) {
        continue;
      }
      for (const StructFieldInfo& f : td.fields) {
        if (f.mut && IsValidStorageType(ctx.analysis, f.type)) {
          cache.has_mutable_struct_field_fresh |= can_fresh;
          cache.has_mutable_struct_field_existing |= has_existing;
        }
      }
      if (cache.has_mutable_struct_field_fresh &&
          cache.has_mutable_struct_field_existing) {
        break;
      }
    }
  }
  return cache.has_mutable_struct_field_fresh ||
         (ctx.site_loop_depth == 0 && cache.has_mutable_struct_field_existing);
}

bool HasMutableArray(const ModuleAnalysis& analysis) {
  for (uint32_t ti = 0; ti < analysis.types.size(); ++ti) {
    if (CanAllocArray(analysis, ti) && analysis.types[ti].element_mut) {
      return true;
    }
  }
  return false;
}

bool HasMutableArrayCached(const SynthContext& ctx) {
  SynthCache& cache = EnsureSynthCache(ctx);
  if (!cache.has_mutable_array_computed) {
    cache.has_mutable_array_computed = true;
    cache.has_mutable_array = HasMutableArray(ctx.analysis);
  }
  return cache.has_mutable_array;
}

bool EmitVoidGcSet(SynthContext& ctx, int depth, std::vector<uint8_t>* out) {
  const bool has_struct = HasMutableStructField(ctx);
  const bool has_array = HasMutableArrayCached(ctx);
  if (!has_struct && !has_array) {
    return false;
  }
  if (has_struct && (!has_array || ctx.rng.Coin())) {
    if (EmitVoidStructSet(ctx, depth, out)) {
      return true;
    }
    return has_array && EmitVoidArraySet(ctx, depth, out);
  }
  if (EmitVoidArraySet(ctx, depth, out)) {
    return true;
  }
  return has_struct && EmitVoidStructSet(ctx, depth, out);
}

bool EmitVoidGcArrayBulk(SynthContext& ctx, int depth,
                         std::vector<uint8_t>* out) {
  if (!HasMutableArrayCached(ctx)) {
    return false;
  }
  if (ctx.rng.Coin()) {
    return EmitVoidArrayFill(ctx, depth, out) ||
           EmitVoidArrayCopy(ctx, depth, out);
  }
  return EmitVoidArrayCopy(ctx, depth, out) ||
         EmitVoidArrayFill(ctx, depth, out);
}

}  // namespace detail
}  // namespace wasm
}  // namespace redline
