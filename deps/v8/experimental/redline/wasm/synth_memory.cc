// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Memory query, growth, and bulk-memory synthesis for `wasm/synth`.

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

REDLINE_TUNABLE(kMemorySizeWeight, "wasm.synth.memory_size_weight", 3, 0, 100,
                "weight of memory.size in EmitInnerMemory");
REDLINE_TUNABLE(kMemoryGrowWeight, "wasm.synth.memory_grow_weight", 1, 0, 100,
                "weight of memory.grow in EmitInnerMemory");
REDLINE_TUNABLE(kMemoryGrowMaxPages, "wasm.synth.max_memory_grow_pages", 1, 0,
                4, "largest page delta for memory.grow outside loops");
REDLINE_TUNABLE(kMemoryBulkMaxBytes, "wasm.synth.max_memory_bulk_bytes", 16, 1,
                16, "largest byte length for bulk memory instructions");
REDLINE_TUNABLE(kMemoryFillWeight, "wasm.synth.memory_fill_weight", 3, 0, 100,
                "weight of memory.fill in EmitVoidBulkMemory");
REDLINE_TUNABLE(kMemoryCopyWeight, "wasm.synth.memory_copy_weight", 3, 0, 100,
                "weight of memory.copy in EmitVoidBulkMemory");
REDLINE_TUNABLE(kMemoryInitWeight, "wasm.synth.memory_init_weight", 2, 0, 100,
                "weight of memory.init in EmitVoidBulkMemory");
REDLINE_TUNABLE(kDataDropWeight, "wasm.synth.data_drop_weight", 1, 0, 100,
                "weight of data.drop in EmitVoidBulkMemory");

std::vector<uint32_t> MatchingMemories(const ModuleAnalysis& analysis,
                                       ValueType type) {
  std::vector<uint32_t> out;
  if (type != ValueType::I32() && type != ValueType::I64()) {
    return out;
  }
  const bool want_64 = (type == ValueType::I64());
  for (uint32_t i = 0; i < analysis.memories.size(); ++i) {
    if (analysis.memories[i].is_memory64 == want_64) {
      out.push_back(i);
    }
  }
  return out;
}

uint32_t SafeBulkLenLimit() {
  return static_cast<uint32_t>(std::max(1, kMemoryBulkMaxBytes.AsInt()));
}

}  // namespace

bool HasMemorySizeOrGrow(const ModuleAnalysis& analysis, ValueType type) {
  return !MatchingMemories(analysis, type).empty();
}

bool EmitInnerMemory(SynthContext& ctx, ValueType type, int depth,
                     std::vector<uint8_t>* out) {
  const std::vector<uint32_t> mems = MatchingMemories(ctx.analysis, type);
  if (mems.empty()) {
    return false;
  }
  const uint32_t mem_index = ctx.rng.Pick(mems);
  const bool is_64 = ctx.analysis.memories[mem_index].is_memory64;

  const double w_size = kMemorySizeWeight();
  const double w_grow = kMemoryGrowWeight();
  if (w_size <= 0.0 && w_grow <= 0.0) {
    return false;
  }
  const bool emit_grow =
      w_grow > 0.0 &&
      (w_size <= 0.0 || ctx.rng.Chance(w_grow / (w_size + w_grow)));

  RollbackGuard guard(ctx, out);
  if (!emit_grow) {
    AppendOpcode(ctx, kOpMemorySize, out);
    EncodeU32Leb(mem_index, out);
    guard.Commit();
    return true;
  }

  // Keep delta at 0 inside loops so repeated iterations cannot grow memory.
  const uint32_t max_delta =
      ctx.site_loop_depth > 0
          ? 0u
          : static_cast<uint32_t>(std::max(0, kMemoryGrowMaxPages.AsInt()));
  if (!EmitBoundedIndex(ctx, is_64, max_delta + 1, std::max(0, depth - 1),
                        out)) {
    return false;
  }
  AppendOpcode(ctx, kOpMemoryGrow, out);
  EncodeU32Leb(mem_index, out);
  guard.Commit();
  return true;
}

bool HasBulkMemory(const ModuleAnalysis& analysis) {
  return !SafeMemories(analysis).empty() ||
         analysis.num_declared_data_segments > 0;
}

bool EmitVoidBulkMemory(SynthContext& ctx, int depth,
                        std::vector<uint8_t>* out) {
  enum class BulkKind : uint8_t {
    kFill,
    kCopy,
    kInit,
    kDataDrop,
  };
  const std::vector<uint32_t> mems = SafeMemories(ctx.analysis);
  const uint32_t num_data = ctx.analysis.num_declared_data_segments;

  std::vector<BulkKind> kinds;
  std::vector<double> weights;
  auto add = [&](BulkKind k, double w) {
    if (w > 0.0) {
      kinds.push_back(k);
      weights.push_back(w);
    }
  };
  if (!mems.empty()) {
    add(BulkKind::kFill, kMemoryFillWeight());
    add(BulkKind::kCopy, kMemoryCopyWeight());
    if (num_data > 0) {
      add(BulkKind::kInit, kMemoryInitWeight());
    }
  }
  if (num_data > 0) {
    add(BulkKind::kDataDrop, kDataDropWeight());
  }
  if (kinds.empty()) {
    return false;
  }

  const int sub_depth = std::max(0, depth - 1);
  const uint32_t len_limit = SafeBulkLenLimit();
  const BulkKind chosen = kinds[ctx.rng.Weighted(weights)];
  RollbackGuard guard(ctx, out);

  switch (chosen) {
    case BulkKind::kFill: {
      const uint32_t mem_index = ctx.rng.Pick(mems);
      const MemoryInfo& mem = ctx.analysis.memories[mem_index];
      if (!EmitMaskedAddress(ctx, mem, sub_depth, out) ||
          !EmitValue(ctx, ValueType::I32(), sub_depth, out) ||
          !EmitBoundedIndex(ctx, mem.is_memory64, len_limit, sub_depth, out)) {
        return false;
      }
      AppendOpcode(ctx, kOpMemoryFill, out);
      EncodeU32Leb(mem_index, out);
      guard.Commit();
      return true;
    }
    case BulkKind::kCopy: {
      const uint32_t dst_idx = ctx.rng.Pick(mems);
      const uint32_t src_idx = ctx.rng.Pick(mems);
      const MemoryInfo& dst = ctx.analysis.memories[dst_idx];
      const MemoryInfo& src = ctx.analysis.memories[src_idx];
      const bool len_is_64 = dst.is_memory64 && src.is_memory64;
      if (!EmitMaskedAddress(ctx, dst, sub_depth, out) ||
          !EmitMaskedAddress(ctx, src, sub_depth, out) ||
          !EmitBoundedIndex(ctx, len_is_64, len_limit, sub_depth, out)) {
        return false;
      }
      AppendOpcode(ctx, kOpMemoryCopy, out);
      EncodeU32Leb(dst_idx, out);
      EncodeU32Leb(src_idx, out);
      guard.Commit();
      return true;
    }
    case BulkKind::kInit: {
      const uint32_t mem_index = ctx.rng.Pick(mems);
      const uint32_t data_idx = static_cast<uint32_t>(ctx.rng.Index(num_data));
      const MemoryInfo& mem = ctx.analysis.memories[mem_index];
      uint32_t seg_len = 0;
      if (data_idx < ctx.analysis.data_segments.size() &&
          ctx.analysis.data_segments[data_idx].is_passive) {
        seg_len = std::min(len_limit,
                           ctx.analysis.data_segments[data_idx].byte_length);
      }
      if (!EmitMaskedAddress(ctx, mem, sub_depth, out)) {
        return false;
      }
      // Source offset 0 and length <= seg_len keep passive copies in bounds.
      EmitI32Const(ctx, 0, out);
      if (seg_len == 0) {
        EmitI32Const(ctx, 0, out);
      } else if (!EmitBoundedIndex(ctx, false, seg_len + 1, sub_depth, out)) {
        return false;
      }
      AppendOpcode(ctx, kOpMemoryInit, out);
      EncodeU32Leb(data_idx, out);
      EncodeU32Leb(mem_index, out);
      guard.Commit();
      return true;
    }
    case BulkKind::kDataDrop: {
      const uint32_t data_idx = static_cast<uint32_t>(ctx.rng.Index(num_data));
      AppendOpcode(ctx, kOpDataDrop, out);
      EncodeU32Leb(data_idx, out);
      guard.Commit();
      return true;
    }
  }
  return false;
}

}  // namespace detail
}  // namespace wasm
}  // namespace redline
