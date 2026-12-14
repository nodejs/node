// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// GC array segment synthesis (`array.new_data`, `array.new_elem`,
// `array.init_data`, `array.init_elem`) for `wasm/synth`.

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include "experimental/redline/core/tunable.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/synth_internal.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {
namespace wasm {
namespace detail {

namespace {

REDLINE_TUNABLE(kGcArraySegMaxLen, "wasm.synth.max_gc_array_seg_len", 4, 1, 64,
                "largest element count for array.new_data, new_elem and init");

uint32_t NumericArrayElementBytes(ValueType elem, bool fp16_enabled) {
  switch (elem.kind) {
    case ValueTypeKind::kI8:
      return 1;
    case ValueTypeKind::kI16:
      return 2;
    case ValueTypeKind::kF16:
      return fp16_enabled ? 2u : 0u;
    case ValueTypeKind::kI32:
    case ValueTypeKind::kF32:
      return 4;
    case ValueTypeKind::kI64:
    case ValueTypeKind::kF64:
      return 8;
    case ValueTypeKind::kV128:
      return 16;
    default:
      return 0;
  }
}

struct ArraySegCandidate {
  uint32_t type_index = 0;
  uint32_t seg_index = 0;
  uint32_t max_elems = 0;
  bool is_data = false;
};

std::vector<ArraySegCandidate> CollectArraySegCandidates(
    const ModuleAnalysis& analysis, bool require_mutable,
    const ValueType* target_type) {
  std::vector<ArraySegCandidate> out;
  const uint32_t cap =
      static_cast<uint32_t>(std::max(1, kGcArraySegMaxLen.AsInt()));

  for (uint32_t ti = 0; ti < analysis.types.size(); ++ti) {
    const TypeDefInfo& td = analysis.types[ti];
    if (td.kind != TypeDefKind::kArray || td.is_shared) {
      continue;
    }
    if (require_mutable && !td.element_mut) {
      continue;
    }
    if (target_type != nullptr &&
        !analysis.IsSubtypeOf(ValueType::IndexedRef(ti, false), *target_type)) {
      continue;
    }
    const uint32_t elem_bytes =
        NumericArrayElementBytes(td.element_type, analysis.fp16_enabled);
    if (elem_bytes > 0) {
      for (uint32_t di = 0; di < analysis.num_declared_data_segments; ++di) {
        uint32_t max_elems = 0;
        if (di < analysis.data_segments.size() &&
            analysis.data_segments[di].is_passive &&
            !analysis.data_segments[di].is_shared) {
          max_elems = std::min(
              cap, analysis.data_segments[di].byte_length / elem_bytes);
        }
        out.push_back(ArraySegCandidate{ti, di, max_elems, true});
      }
    } else if (td.element_type.IsRef()) {
      for (uint32_t ei = 0; ei < analysis.elem_segments.size(); ++ei) {
        const ElemSegmentInfo& seg = analysis.elem_segments[ei];
        if (seg.is_shared || !analysis.IsSubtypeOf(seg.type, td.element_type)) {
          continue;
        }
        const uint32_t max_elems =
            seg.is_passive ? std::min(cap, seg.element_count) : 0u;
        out.push_back(ArraySegCandidate{ti, ei, max_elems, false});
      }
    }
  }
  return out;
}

}  // namespace

bool HasGcArraySegAlloc(const ModuleAnalysis& analysis, ValueType type) {
  if (!type.IsRef() || type.shared || type.exact) {
    return false;
  }
  return !CollectArraySegCandidates(analysis, false, &type).empty();
}

bool EmitInnerGcArraySegAlloc(SynthContext& ctx, ValueType type, int depth,
                              std::vector<uint8_t>* out) {
  if (!type.IsRef() || type.shared || type.exact) {
    return false;
  }
  const std::vector<ArraySegCandidate> cands =
      CollectArraySegCandidates(ctx.analysis, false, &type);
  if (cands.empty()) {
    return false;
  }
  const ArraySegCandidate cand = ctx.rng.Pick(cands);
  const int sub_depth = std::max(0, depth - 1);
  RollbackGuard guard(ctx, out);
  EmitI32Const(ctx, 0, out);
  if (cand.max_elems == 0) {
    EmitI32Const(ctx, 0, out);
  } else if (!EmitBoundedIndex(ctx, false, cand.max_elems + 1, sub_depth,
                               out)) {
    return false;
  }
  AppendOpcode(ctx, cand.is_data ? kOpArrayNewData : kOpArrayNewElem, out);
  EncodeU32Leb(cand.type_index, out);
  EncodeU32Leb(cand.seg_index, out);
  guard.Commit();
  return true;
}

bool HasGcArraySegInit(const ModuleAnalysis& analysis) {
  return !CollectArraySegCandidates(analysis, true, nullptr).empty();
}

bool EmitVoidGcArraySegInit(SynthContext& ctx, int depth,
                            std::vector<uint8_t>* out) {
  const std::vector<ArraySegCandidate> cands =
      CollectArraySegCandidates(ctx.analysis, true, nullptr);
  if (cands.empty()) {
    return false;
  }
  const ArraySegCandidate cand = ctx.rng.Pick(cands);
  const int sub_depth = std::max(0, depth - 1);
  RollbackGuard guard(ctx, out);
  // Prefer a non-null array value to avoid null-reference traps.
  if (!EmitValue(ctx, ValueType::IndexedRef(cand.type_index, false), sub_depth,
                 out) &&
      !EmitValue(ctx, ValueType::IndexedRef(cand.type_index, true), sub_depth,
                 out)) {
    return false;
  }
  // Destination index 0, source offset 0, and length 0 avoid out-of-bounds
  // traps when the target array is shorter than the segment.
  EmitI32Const(ctx, 0, out);
  EmitI32Const(ctx, 0, out);
  if (cand.max_elems == 0 || ctx.rng.Coin()) {
    EmitI32Const(ctx, 0, out);
  } else if (!EmitBoundedIndex(ctx, false, cand.max_elems + 1, sub_depth,
                               out)) {
    return false;
  }
  AppendOpcode(ctx, cand.is_data ? kOpArrayInitData : kOpArrayInitElem, out);
  EncodeU32Leb(cand.type_index, out);
  EncodeU32Leb(cand.seg_index, out);
  guard.Commit();
  return true;
}

}  // namespace detail
}  // namespace wasm
}  // namespace redline
