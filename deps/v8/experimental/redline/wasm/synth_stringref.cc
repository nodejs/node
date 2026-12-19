// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// WebAssembly stringref synthesis helpers. Every emitter requires
// `analysis.stringref_enabled` so pre-staged stringref instructions are emitted
// only inside modules that already enable stringref.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "experimental/redline/core/tunable.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/synth.h"
#include "experimental/redline/wasm/synth_internal.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {
namespace wasm {
namespace detail {

namespace {

REDLINE_TUNABLE(kSynthStringTrapNullChance,
                "wasm.synth.string_trap_null_chance", 0.02, 0, 1,
                "probability of passing nullable stringref to trapping ops");
REDLINE_TUNABLE(
    kSynthStringTrapBadCodePointChance,
    "wasm.synth.string_trap_codepoint_chance", 0.05, 0, 1,
    "probability of passing unmasked i32 to string.from_code_point");
REDLINE_TUNABLE(kSynthStringTrapLongEncodeChance,
                "wasm.synth.string_trap_long_encode_chance", 0.05, 0, 1,
                "probability of encoding non-leaf strings into memory/arrays");
REDLINE_TUNABLE(kSynthStringMaxSliceLen, "wasm.synth.max_string_slice_len", 4,
                1, 8,
                "maximum bounded element/byte slice length for stringref");

bool IsStringViewType(ValueType t) {
  return t.kind == ValueTypeKind::kStringViewWtf8 ||
         t.kind == ValueTypeKind::kStringViewWtf16 ||
         t.kind == ValueTypeKind::kStringViewIter;
}

uint32_t MaxSliceLen() {
  return static_cast<uint32_t>(std::max(1, kSynthStringMaxSliceLen.AsInt()));
}

bool EmitNonNullStringLeaf(SynthContext& ctx, std::vector<uint8_t>* out) {
  if (ctx.analysis.num_stringref_literals > 0 && ctx.rng.Coin()) {
    const uint32_t idx = static_cast<uint32_t>(
        ctx.rng.Index(ctx.analysis.num_stringref_literals));
    AppendOpcode(ctx, kOpStringConst, out);
    EncodeU32Leb(idx, out);
    return true;
  }
  const int32_t cp = static_cast<int32_t>('A' + ctx.rng.Index(26));
  EmitI32Const(ctx, cp, out);
  AppendOpcode(ctx, kOpStringFromCodePoint, out);
  return true;
}

std::vector<uint32_t> CollectPackedArrays(const ModuleAnalysis& analysis,
                                          StringRefArrayKind kind,
                                          bool require_mutable) {
  std::vector<uint32_t> out;
  const ValueTypeKind elem_kind = kind == StringRefArrayKind::kI8
                                      ? ValueTypeKind::kI8
                                      : ValueTypeKind::kI16;
  for (uint32_t ti = 0; ti < analysis.types.size(); ++ti) {
    const TypeDefInfo& td = analysis.types[ti];
    if (td.kind != TypeDefKind::kArray || td.is_shared) {
      continue;
    }
    if (td.element_type.kind != elem_kind) {
      continue;
    }
    if (require_mutable && !td.element_mut) {
      continue;
    }
    out.push_back(ti);
  }
  return out;
}

bool StringRefOpEligible(const SynthContext& ctx,
                         const SynthStringRefOpcode& op, ValueType target_type,
                         bool accept_two_i32) {
  if (op.results.size() == 2 && !accept_two_i32) {
    if (target_type != ValueType::I32()) {
      return false;
    }
  } else if (op.results.size() == 1) {
    if (!ctx.analysis.IsSubtypeOf(op.results[0], target_type)) {
      return false;
    }
  } else if (op.results.empty()) {
    return false;
  }

  if (op.imm == StringRefImmKind::kStringConst &&
      ctx.analysis.num_stringref_literals == 0) {
    return false;
  }
  if (op.imm == StringRefImmKind::kMemory &&
      SafeMemories(ctx.analysis).empty()) {
    return false;
  }
  if (op.array_kind != StringRefArrayKind::kNone &&
      CollectPackedArrays(ctx.analysis, op.array_kind, op.array_write)
          .empty()) {
    return false;
  }
  return true;
}

bool EmitCodePointArg(SynthContext& ctx, int depth, std::vector<uint8_t>* out) {
  if (!EmitValue(ctx, ValueType::I32(), depth, out)) {
    return false;
  }
  if (!ctx.rng.Chance(kSynthStringTrapBadCodePointChance())) {
    EmitI32Const(ctx, 0x7f, out);
    AppendOpcode(ctx, kOpI32And, out);
  }
  return true;
}

bool EmitStringRefArg(SynthContext& ctx, int depth, bool short_safe,
                      std::vector<uint8_t>* out) {
  if (short_safe && !ctx.rng.Chance(kSynthStringTrapLongEncodeChance())) {
    return EmitNonNullStringLeaf(ctx, out);
  }
  const bool allow_null = ctx.rng.Chance(kSynthStringTrapNullChance());
  const ValueType str_t =
      ValueType::AbstractRef(ValueTypeKind::kStringRef, allow_null);
  return EmitValue(ctx, str_t, depth, out);
}

bool EmitStringRefOpcode(SynthContext& ctx, const SynthStringRefOpcode& op,
                         int depth, bool drop_second_i32,
                         std::vector<uint8_t>* out) {
  const int sub_depth = std::max(0, depth - 1);
  uint32_t mem_idx = 0;
  if (op.imm == StringRefImmKind::kMemory) {
    const std::vector<uint32_t> mems = SafeMemories(ctx.analysis);
    if (mems.empty()) {
      return false;
    }
    mem_idx = ctx.rng.Pick(mems);
  }

  const bool is_mem_encode =
      op.imm == StringRefImmKind::kMemory && op.mem_addr_param_index == 1;
  const bool is_arr_encode =
      op.array_kind != StringRefArrayKind::kNone && op.array_write;
  const bool short_safe = is_mem_encode || is_arr_encode;
  const uint32_t max_slice = MaxSliceLen();

  RollbackGuard guard(ctx, out);
  for (size_t i = 0; i < op.params.size(); ++i) {
    if (op.opcode == static_cast<uint32_t>(kOpStringFromCodePoint)) {
      if (!EmitCodePointArg(ctx, sub_depth, out)) {
        return false;
      }
      continue;
    }
    if (static_cast<int>(i) == op.mem_addr_param_index) {
      const MemoryInfo& mem = ctx.analysis.memories[mem_idx];
      if (!EmitMaskedAddress(ctx, mem, sub_depth, out)) {
        return false;
      }
      continue;
    }
    if (static_cast<int>(i) == op.array_param_index) {
      const std::vector<uint32_t> arrays =
          CollectPackedArrays(ctx.analysis, op.array_kind, op.array_write);
      if (arrays.empty()) {
        return false;
      }
      const uint32_t arr_ti = ctx.rng.Pick(arrays);
      if (op.array_write || sub_depth <= 0) {
        EmitI32Const(ctx, static_cast<int32_t>(max_slice), out);
        AppendOpcode(ctx, kOpArrayNewDefault, out);
        EncodeU32Leb(arr_ti, out);
      } else if (!EmitValue(ctx, ValueType::IndexedRef(arr_ti, false),
                            sub_depth, out)) {
        return false;
      }
      continue;
    }

    const ValueType& p = op.params[i];
    if (p.kind == ValueTypeKind::kStringRef) {
      if (!EmitStringRefArg(ctx, sub_depth, short_safe, out)) {
        return false;
      }
      continue;
    }
    if (p.kind == ValueTypeKind::kI32) {
      if (op.array_write && i == 2) {
        EmitI32Const(ctx, 0, out);
      } else if (op.array_kind != StringRefArrayKind::kNone &&
                 !op.array_write) {
        EmitI32Const(ctx, 0, out);
      } else if (op.imm == StringRefImmKind::kMemory &&
                 op.mem_addr_param_index == 0) {
        if (!EmitBoundedIndex(ctx, false, max_slice + 1, sub_depth, out)) {
          return false;
        }
      } else if (p == ValueType::I32() && !op.params.empty() &&
                 IsStringViewType(op.params[0])) {
        if (!EmitBoundedIndex(ctx, false, 1, sub_depth, out)) {
          return false;
        }
      } else {
        if (!EmitBoundedIndex(ctx, false, max_slice + 1, sub_depth, out)) {
          return false;
        }
      }
      continue;
    }
    if (!EmitValue(ctx, p, sub_depth, out)) {
      return false;
    }
  }

  AppendOpcode(ctx, op.opcode, out);
  if (op.imm == StringRefImmKind::kMemory) {
    EncodeU32Leb(mem_idx, out);
  } else if (op.imm == StringRefImmKind::kStringConst) {
    const uint32_t idx = static_cast<uint32_t>(
        ctx.rng.Index(ctx.analysis.num_stringref_literals));
    EncodeU32Leb(idx, out);
  }
  if (op.produces_two_i32 && drop_second_i32) {
    AppendOpcode(ctx, kOpDrop, out);
  }
  guard.Commit();
  return true;
}

}  // namespace

bool HasStringRefLeaf(const ModuleAnalysis& analysis, ValueType type) {
  if (!analysis.stringref_enabled || !type.IsRef() || type.shared ||
      type.exact) {
    return false;
  }
  if (type.kind == ValueTypeKind::kStringRef) {
    return true;
  }
  return IsStringViewType(type) && !type.nullable;
}

bool EmitStringRefLeaf(SynthContext& ctx, ValueType type,
                       std::vector<uint8_t>* out) {
  if (!HasStringRefLeaf(ctx.analysis, type)) {
    return false;
  }
  RollbackGuard guard(ctx, out);
  if (!EmitNonNullStringLeaf(ctx, out)) {
    return false;
  }
  if (type.kind == ValueTypeKind::kStringViewWtf8) {
    AppendOpcode(ctx, kOpStringAsWtf8, out);
  } else if (type.kind == ValueTypeKind::kStringViewWtf16) {
    AppendOpcode(ctx, kOpStringAsWtf16, out);
  } else if (type.kind == ValueTypeKind::kStringViewIter) {
    AppendOpcode(ctx, kOpStringAsIter, out);
  }
  guard.Commit();
  return true;
}

bool HasStringRefInner(const SynthContext& ctx, ValueType type) {
  if (!ctx.analysis.stringref_enabled) {
    return false;
  }
  if (IsStringViewType(type) && type.nullable) {
    return false;
  }
  for (const SynthStringRefOpcode& op : AllSynthStringRefOpcodes()) {
    if (StringRefOpEligible(ctx, op, type, /*accept_two_i32=*/false)) {
      return true;
    }
  }
  return false;
}

bool EmitInnerStringRef(SynthContext& ctx, ValueType type, int depth,
                        std::vector<uint8_t>* out) {
  if (!ctx.analysis.stringref_enabled) {
    return false;
  }
  if (IsStringViewType(type) && type.nullable) {
    return false;
  }
  std::vector<const SynthStringRefOpcode*> cands;
  for (const SynthStringRefOpcode& op : AllSynthStringRefOpcodes()) {
    if (StringRefOpEligible(ctx, op, type, /*accept_two_i32=*/false)) {
      cands.push_back(&op);
    }
  }
  while (!cands.empty()) {
    const size_t pick = ctx.rng.Index(cands.size());
    if (EmitStringRefOpcode(ctx, *cands[pick], depth,
                            /*drop_second_i32=*/true, out)) {
      return true;
    }
    cands.erase(cands.begin() + static_cast<ptrdiff_t>(pick));
  }
  return false;
}

bool HasStringRefVoid(const ModuleAnalysis& analysis) {
  return analysis.stringref_enabled;
}

bool EmitVoidStringRef(SynthContext& ctx, int depth,
                       std::vector<uint8_t>* out) {
  if (!ctx.analysis.stringref_enabled) {
    return false;
  }
  std::vector<const SynthStringRefOpcode*> cands;
  for (const SynthStringRefOpcode& op : AllSynthStringRefOpcodes()) {
    if (op.imm == StringRefImmKind::kStringConst &&
        ctx.analysis.num_stringref_literals == 0) {
      continue;
    }
    if (op.imm == StringRefImmKind::kMemory &&
        SafeMemories(ctx.analysis).empty()) {
      continue;
    }
    if (op.array_kind != StringRefArrayKind::kNone &&
        CollectPackedArrays(ctx.analysis, op.array_kind, op.array_write)
            .empty()) {
      continue;
    }
    cands.push_back(&op);
  }
  while (!cands.empty()) {
    const size_t pick = ctx.rng.Index(cands.size());
    const SynthStringRefOpcode& op = *cands[pick];
    RollbackGuard guard(ctx, out);
    if (EmitStringRefOpcode(ctx, op, depth, /*drop_second_i32=*/false, out)) {
      EmitDrops(ctx, op.results.size(), out);
      guard.Commit();
      return true;
    }
    cands.erase(cands.begin() + static_cast<ptrdiff_t>(pick));
  }
  return false;
}

}  // namespace detail
}  // namespace wasm
}  // namespace redline
