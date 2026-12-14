// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// WebAssembly threads and atomic memory synthesis for `wasm/synth`.

#include <algorithm>
#include <cstdint>
#include <vector>

#include "experimental/redline/core/tunable.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/synth_internal.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {
namespace wasm {
namespace detail {

namespace {

constexpr uint32_t kMemArgHasMemoryIndex = 0x40u;

REDLINE_TUNABLE(kAtomicSharedBias, "wasm.synth.atomic_shared_chance", 0.8, 0, 1,
                "probability of preferring a shared memory for atomic ops");
REDLINE_TUNABLE(kAtomicFenceWeight, "wasm.synth.atomic_fence_weight", 1, 0, 100,
                "weight of atomic.fence in EmitVoidAtomic");
REDLINE_TUNABLE(kAtomicStoreWeight, "wasm.synth.atomic_store_weight", 3, 0, 100,
                "weight of atomic store in EmitVoidAtomic");
REDLINE_TUNABLE(kAtomicRmwVoidWeight, "wasm.synth.atomic_rmw_void_weight", 2, 0,
                100, "weight of atomic RMW, load, notify or wait plus drop");

std::vector<uint32_t> SafeSharedMemories(const ModuleAnalysis& analysis) {
  std::vector<uint32_t> out;
  for (uint32_t idx : SafeMemories(analysis)) {
    if (analysis.memories[idx].is_shared) {
      out.push_back(idx);
    }
  }
  return out;
}

bool PickAtomicMemory(SynthContext& ctx, bool require_shared,
                      uint32_t* mem_index) {
  const std::vector<uint32_t> shared = SafeSharedMemories(ctx.analysis);
  if (require_shared) {
    if (shared.empty()) {
      return false;
    }
    *mem_index = ctx.rng.Pick(shared);
    return true;
  }
  const std::vector<uint32_t> all = SafeMemories(ctx.analysis);
  if (all.empty()) {
    return false;
  }
  if (!shared.empty() && ctx.rng.Chance(kAtomicSharedBias())) {
    *mem_index = ctx.rng.Pick(shared);
    return true;
  }
  *mem_index = ctx.rng.Pick(all);
  return true;
}

void AppendAtomicMemArg(SynthContext& ctx, const SynthAtomicOpcode& op,
                        uint32_t mem_index, std::vector<uint8_t>* out) {
  AppendOpcode(ctx, op.opcode, out);
  uint32_t flags = op.access_size_log2;
  if (mem_index != 0) {
    flags |= kMemArgHasMemoryIndex;
  }
  EncodeU32Leb(flags, out);
  if (mem_index != 0) {
    EncodeU32Leb(mem_index, out);
  }
  // Offset 0 keeps the naturally aligned masked address aligned.
  EncodeU64Leb(0, out);
}

bool EmitAtomicOp(SynthContext& ctx, const SynthAtomicOpcode& op,
                  uint32_t mem_index, int depth, std::vector<uint8_t>* out) {
  const MemoryInfo& mem = ctx.analysis.memories[mem_index];
  const std::vector<ValueType>& params =
      mem.is_memory64 ? op.params64 : op.params32;
  if (params.empty()) {
    return false;
  }
  const int sub_depth = std::max(0, depth - 1);
  RollbackGuard guard(ctx, out);
  if (!EmitMaskedAddress(ctx, mem, sub_depth, out, op.access_size_log2)) {
    return false;
  }
  for (size_t i = 1; i < params.size(); ++i) {
    if (op.is_wait && i + 1 == params.size()) {
      // Zero timeout (0 & 0) returns immediately and resists single const
      // flips.
      EmitI64Const(ctx, 0, out);
      EmitI64Const(ctx, 0, out);
      AppendOpcode(ctx, kOpI64And, out);
      continue;
    }
    if (!EmitValue(ctx, params[i], sub_depth, out)) {
      return false;
    }
  }
  AppendAtomicMemArg(ctx, op, mem_index, out);
  guard.Commit();
  return true;
}

}  // namespace

bool HasAtomicLoadOrRmw(const SynthContext& ctx, ValueType type) {
  if (type != ValueType::I32() && type != ValueType::I64()) {
    return false;
  }
  return !SafeMemories(ctx.analysis).empty() &&
         !AllSynthAtomicOpcodes().empty();
}

bool EmitInnerAtomic(SynthContext& ctx, ValueType type, int depth,
                     std::vector<uint8_t>* out) {
  if (type != ValueType::I32() && type != ValueType::I64()) {
    return false;
  }
  const bool has_shared = !SafeSharedMemories(ctx.analysis).empty();
  std::vector<const SynthAtomicOpcode*> cands;
  for (const SynthAtomicOpcode& op : AllSynthAtomicOpcodes()) {
    if (op.is_store || op.results.size() != 1 || op.results[0] != type) {
      continue;
    }
    if (op.is_wait && !has_shared) {
      continue;
    }
    cands.push_back(&op);
  }
  if (cands.empty()) {
    return false;
  }
  const SynthAtomicOpcode& op = *ctx.rng.Pick(cands);
  uint32_t mem_index = 0;
  if (!PickAtomicMemory(ctx, op.is_wait, &mem_index)) {
    return false;
  }
  return EmitAtomicOp(ctx, op, mem_index, depth, out);
}

bool EmitVoidAtomic(SynthContext& ctx, int depth, std::vector<uint8_t>* out) {
  enum class AtomicVoidKind : uint8_t {
    kFence,
    kStore,
    kValueDrop,
  };
  const bool has_mem = !SafeMemories(ctx.analysis).empty();
  std::vector<AtomicVoidKind> kinds;
  std::vector<double> weights;
  auto add = [&](AtomicVoidKind k, double w) {
    if (w > 0.0) {
      kinds.push_back(k);
      weights.push_back(w);
    }
  };
  add(AtomicVoidKind::kFence, kAtomicFenceWeight());
  if (has_mem) {
    add(AtomicVoidKind::kStore, kAtomicStoreWeight());
    add(AtomicVoidKind::kValueDrop, kAtomicRmwVoidWeight());
  }
  if (kinds.empty()) {
    return false;
  }
  const AtomicVoidKind chosen = kinds[ctx.rng.Weighted(weights)];
  if (chosen == AtomicVoidKind::kFence) {
    AppendOpcode(ctx, kOpAtomicFence, out);
    // Reserved memory order byte (0 = seq_cst).
    out->push_back(0x00);
    return true;
  }
  if (chosen == AtomicVoidKind::kStore) {
    std::vector<const SynthAtomicOpcode*> stores;
    for (const SynthAtomicOpcode& op : AllSynthAtomicOpcodes()) {
      if (op.is_store) {
        stores.push_back(&op);
      }
    }
    if (stores.empty()) {
      return false;
    }
    uint32_t mem_index = 0;
    if (!PickAtomicMemory(ctx, false, &mem_index)) {
      return false;
    }
    return EmitAtomicOp(ctx, *ctx.rng.Pick(stores), mem_index, depth, out);
  }
  const ValueType result_type =
      ctx.rng.Coin() ? ValueType::I32() : ValueType::I64();
  RollbackGuard guard(ctx, out);
  if (!EmitInnerAtomic(ctx, result_type, depth, out)) {
    return false;
  }
  AppendOpcode(ctx, kOpDrop, out);
  guard.Commit();
  return true;
}

}  // namespace detail
}  // namespace wasm
}  // namespace redline
