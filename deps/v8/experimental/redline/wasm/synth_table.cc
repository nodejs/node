// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Table and element-segment synthesis for `wasm/synth`.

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

REDLINE_TUNABLE(kTableGetWeight, "wasm.synth.table_get_weight", 3, 0, 100,
                "weight of table.get in EmitInnerTable");
REDLINE_TUNABLE(kTableSizeWeight, "wasm.synth.table_size_weight", 2, 0, 100,
                "weight of table.size in EmitInnerTable");
REDLINE_TUNABLE(kTableGrowWeight, "wasm.synth.table_grow_weight", 1, 0, 100,
                "weight of table.grow in EmitInnerTable");
REDLINE_TUNABLE(kTableGrowMaxElems, "wasm.synth.max_table_grow_elems", 1, 0, 4,
                "largest element delta for table.grow outside loops");
REDLINE_TUNABLE(kTableSetWeight, "wasm.synth.table_set_weight", 3, 0, 100,
                "weight of table.set in EmitVoidTable");
REDLINE_TUNABLE(kTableFillWeight, "wasm.synth.table_fill_weight", 2, 0, 100,
                "weight of table.fill in EmitVoidTable");
REDLINE_TUNABLE(kTableCopyWeight, "wasm.synth.table_copy_weight", 2, 0, 100,
                "weight of table.copy in EmitVoidTable");
REDLINE_TUNABLE(kTableInitWeight, "wasm.synth.table_init_weight", 2, 0, 100,
                "weight of table.init in EmitVoidTable");
REDLINE_TUNABLE(kElemDropWeight, "wasm.synth.elem_drop_weight", 1, 0, 100,
                "weight of elem.drop in EmitVoidTable");
REDLINE_TUNABLE(kTableBulkMaxElems, "wasm.synth.max_table_bulk_elems", 4, 1, 64,
                "largest element count for table.fill, table.copy and init");

bool IsFuncRefType(const ModuleAnalysis& analysis, ValueType t) {
  if (t.kind == ValueTypeKind::kFuncRef ||
      t.kind == ValueTypeKind::kNoFuncRef) {
    return true;
  }
  return t.IsIndexedRef() && t.type_index < analysis.types.size() &&
         analysis.types[t.type_index].kind == TypeDefKind::kFunction;
}

// Emits a table element value that cannot introduce an indirect-call cycle.
bool EmitSafeTableElement(SynthContext& ctx, ValueType elem_type, int depth,
                          std::vector<uint8_t>* out) {
  if (elem_type.shared || elem_type.exact) {
    return false;
  }
  if (IsFuncRefType(ctx.analysis, elem_type)) {
    std::vector<uint32_t> safe_funcs;
    for (uint32_t fi : MatchingDeclaredFuncRefs(ctx.analysis, elem_type)) {
      if (!ctx.analysis.CanFunctionReach(fi, ctx.fn.index)) {
        safe_funcs.push_back(fi);
      }
    }
    std::vector<uint8_t> null_heap;
    const bool can_null =
        elem_type.nullable && EncodeHeapType(elem_type, &null_heap);
    if (!safe_funcs.empty() && (!can_null || ctx.rng.Coin())) {
      AppendOpcode(ctx, kOpRefFunc, out);
      EncodeU32Leb(ctx.rng.Pick(safe_funcs), out);
      return true;
    }
    if (can_null) {
      AppendOpcode(ctx, kOpRefNull, out);
      out->insert(out->end(), null_heap.begin(), null_heap.end());
      return true;
    }
    return false;
  }
  return EmitValue(ctx, elem_type, depth, out);
}

std::vector<uint32_t> TablesForGet(const ModuleAnalysis& analysis,
                                   ValueType type) {
  std::vector<uint32_t> out;
  for (uint32_t i = 0; i < analysis.tables.size(); ++i) {
    const TableInfo& t = analysis.tables[i];
    if (!t.is_shared && t.initial_size > 0 &&
        analysis.IsSubtypeOf(t.element_type, type)) {
      out.push_back(i);
    }
  }
  return out;
}

std::vector<uint32_t> TablesForIndexType(const ModuleAnalysis& analysis,
                                         ValueType type) {
  std::vector<uint32_t> out;
  if (type != ValueType::I32() && type != ValueType::I64()) {
    return out;
  }
  const bool want_64 = (type == ValueType::I64());
  for (uint32_t i = 0; i < analysis.tables.size(); ++i) {
    const TableInfo& t = analysis.tables[i];
    if (!t.is_shared && t.is_table64 == want_64) {
      out.push_back(i);
    }
  }
  return out;
}

}  // namespace

bool HasTableValue(const ModuleAnalysis& analysis, ValueType type) {
  return !TablesForGet(analysis, type).empty() ||
         !TablesForIndexType(analysis, type).empty();
}

bool EmitInnerTable(SynthContext& ctx, ValueType type, int depth,
                    std::vector<uint8_t>* out) {
  enum class TableValKind : uint8_t {
    kGet,
    kSize,
    kGrow,
  };
  const std::vector<uint32_t> get_tables = TablesForGet(ctx.analysis, type);
  const std::vector<uint32_t> idx_tables =
      TablesForIndexType(ctx.analysis, type);

  std::vector<TableValKind> kinds;
  std::vector<double> weights;
  auto add = [&](TableValKind k, double w) {
    if (w > 0.0) {
      kinds.push_back(k);
      weights.push_back(w);
    }
  };
  if (!get_tables.empty()) {
    add(TableValKind::kGet, kTableGetWeight());
  }
  if (!idx_tables.empty()) {
    add(TableValKind::kSize, kTableSizeWeight());
    add(TableValKind::kGrow, kTableGrowWeight());
  }
  if (kinds.empty()) {
    return false;
  }

  const int sub_depth = std::max(0, depth - 1);
  while (!kinds.empty()) {
    const size_t pick = ctx.rng.Weighted(weights);
    const TableValKind chosen = kinds[pick];
    RollbackGuard guard(ctx, out);
    bool ok = false;
    switch (chosen) {
      case TableValKind::kGet: {
        const uint32_t ti = ctx.rng.Pick(get_tables);
        const TableInfo& t = ctx.analysis.tables[ti];
        if (EmitBoundedIndex(ctx, t.is_table64, t.initial_size, sub_depth,
                             out)) {
          AppendOpcode(ctx, kOpTableGet, out);
          EncodeU32Leb(ti, out);
          guard.Commit();
          ok = true;
        }
        break;
      }
      case TableValKind::kSize: {
        const uint32_t ti = ctx.rng.Pick(idx_tables);
        AppendOpcode(ctx, kOpTableSize, out);
        EncodeU32Leb(ti, out);
        guard.Commit();
        ok = true;
        break;
      }
      case TableValKind::kGrow: {
        const uint32_t ti = ctx.rng.Pick(idx_tables);
        const TableInfo& t = ctx.analysis.tables[ti];
        const uint32_t max_delta = ctx.site_loop_depth > 0
                                       ? 0u
                                       : static_cast<uint32_t>(std::max(
                                             0, kTableGrowMaxElems.AsInt()));
        if (EmitSafeTableElement(ctx, t.element_type, sub_depth, out) &&
            EmitBoundedIndex(ctx, t.is_table64, max_delta + 1, sub_depth,
                             out)) {
          AppendOpcode(ctx, kOpTableGrow, out);
          EncodeU32Leb(ti, out);
          guard.Commit();
          ok = true;
        }
        break;
      }
    }
    if (ok) {
      return true;
    }
    kinds.erase(kinds.begin() + static_cast<ptrdiff_t>(pick));
    weights.erase(weights.begin() + static_cast<ptrdiff_t>(pick));
  }
  return false;
}

bool HasTableVoid(const ModuleAnalysis& analysis) {
  for (const TableInfo& t : analysis.tables) {
    if (!t.is_shared) {
      return true;
    }
  }
  return !analysis.elem_segments.empty();
}

bool EmitVoidTable(SynthContext& ctx, int depth, std::vector<uint8_t>* out) {
  enum class TableVoidKind : uint8_t {
    kSet,
    kFill,
    kCopy,
    kInit,
    kElemDrop,
  };

  std::vector<uint32_t> non_shared_tables;
  std::vector<uint32_t> sized_tables;
  for (uint32_t i = 0; i < ctx.analysis.tables.size(); ++i) {
    if (!ctx.analysis.tables[i].is_shared) {
      non_shared_tables.push_back(i);
      if (ctx.analysis.tables[i].initial_size > 0) {
        sized_tables.push_back(i);
      }
    }
  }
  std::vector<std::pair<uint32_t, uint32_t>> copy_pairs;
  for (uint32_t dst : non_shared_tables) {
    for (uint32_t src : non_shared_tables) {
      const TableInfo& dt = ctx.analysis.tables[dst];
      const TableInfo& st = ctx.analysis.tables[src];
      if (!ctx.analysis.IsSubtypeOf(st.element_type, dt.element_type)) {
        continue;
      }
      // Keep cross-table copies out of funcref tables to avoid call cycles.
      if (dst != src && IsFuncRefType(ctx.analysis, dt.element_type)) {
        continue;
      }
      copy_pairs.emplace_back(dst, src);
    }
  }
  std::vector<std::pair<uint32_t, uint32_t>> init_pairs;
  for (uint32_t ei = 0; ei < ctx.analysis.elem_segments.size(); ++ei) {
    const ElemSegmentInfo& seg = ctx.analysis.elem_segments[ei];
    if (seg.is_shared) {
      continue;
    }
    for (uint32_t ti : non_shared_tables) {
      if (ctx.analysis.IsSubtypeOf(seg.type,
                                   ctx.analysis.tables[ti].element_type)) {
        init_pairs.emplace_back(ei, ti);
      }
    }
  }

  std::vector<TableVoidKind> kinds;
  std::vector<double> weights;
  auto add = [&](TableVoidKind k, double w) {
    if (w > 0.0) {
      kinds.push_back(k);
      weights.push_back(w);
    }
  };
  if (!sized_tables.empty()) {
    add(TableVoidKind::kSet, kTableSetWeight());
  }
  if (!non_shared_tables.empty()) {
    add(TableVoidKind::kFill, kTableFillWeight());
  }
  if (!copy_pairs.empty()) {
    add(TableVoidKind::kCopy, kTableCopyWeight());
  }
  if (!init_pairs.empty()) {
    add(TableVoidKind::kInit, kTableInitWeight());
  }
  if (!ctx.analysis.elem_segments.empty()) {
    add(TableVoidKind::kElemDrop, kElemDropWeight());
  }

  const int sub_depth = std::max(0, depth - 1);
  const uint32_t max_bulk =
      static_cast<uint32_t>(std::max(1, kTableBulkMaxElems.AsInt()));

  while (!kinds.empty()) {
    const size_t pick = ctx.rng.Weighted(weights);
    const TableVoidKind chosen = kinds[pick];
    RollbackGuard guard(ctx, out);
    bool ok = false;
    switch (chosen) {
      case TableVoidKind::kSet: {
        const uint32_t ti = ctx.rng.Pick(sized_tables);
        const TableInfo& t = ctx.analysis.tables[ti];
        if (EmitBoundedIndex(ctx, t.is_table64, t.initial_size, sub_depth,
                             out) &&
            EmitSafeTableElement(ctx, t.element_type, sub_depth, out)) {
          AppendOpcode(ctx, kOpTableSet, out);
          EncodeU32Leb(ti, out);
          guard.Commit();
          ok = true;
        }
        break;
      }
      case TableVoidKind::kFill: {
        const uint32_t ti = ctx.rng.Pick(non_shared_tables);
        const TableInfo& t = ctx.analysis.tables[ti];
        const uint32_t count = std::min(max_bulk, t.initial_size);
        const uint32_t dst_limit =
            t.initial_size > count ? (t.initial_size - count + 1) : 1u;
        if (EmitBoundedIndex(ctx, t.is_table64, dst_limit, sub_depth, out) &&
            EmitSafeTableElement(ctx, t.element_type, sub_depth, out) &&
            EmitBoundedIndex(ctx, t.is_table64, count + 1, sub_depth, out)) {
          AppendOpcode(ctx, kOpTableFill, out);
          EncodeU32Leb(ti, out);
          guard.Commit();
          ok = true;
        }
        break;
      }
      case TableVoidKind::kCopy: {
        const auto [dst_idx, src_idx] = ctx.rng.Pick(copy_pairs);
        const TableInfo& dt = ctx.analysis.tables[dst_idx];
        const TableInfo& st = ctx.analysis.tables[src_idx];
        const uint32_t count =
            IsFuncRefType(ctx.analysis, dt.element_type)
                ? 0u
                : std::min({max_bulk, dt.initial_size, st.initial_size});
        const uint32_t dst_limit =
            dt.initial_size > count ? (dt.initial_size - count + 1) : 1u;
        const uint32_t src_limit =
            st.initial_size > count ? (st.initial_size - count + 1) : 1u;
        const bool len_is_64 = dt.is_table64 && st.is_table64;
        if (EmitBoundedIndex(ctx, dt.is_table64, dst_limit, sub_depth, out) &&
            EmitBoundedIndex(ctx, st.is_table64, src_limit, sub_depth, out) &&
            EmitBoundedIndex(ctx, len_is_64, count + 1, sub_depth, out)) {
          AppendOpcode(ctx, kOpTableCopy, out);
          EncodeU32Leb(dst_idx, out);
          EncodeU32Leb(src_idx, out);
          guard.Commit();
          ok = true;
        }
        break;
      }
      case TableVoidKind::kInit: {
        const auto [ei, ti] = ctx.rng.Pick(init_pairs);
        const TableInfo& t = ctx.analysis.tables[ti];
        const ElemSegmentInfo& seg = ctx.analysis.elem_segments[ei];
        // Use length 0 for non-passive or funcref segments to prevent traps
        // and indirect-call cycles.
        const bool safe_copy =
            seg.is_passive && !IsFuncRefType(ctx.analysis, t.element_type);
        const uint32_t count =
            safe_copy ? std::min({max_bulk, t.initial_size, seg.element_count})
                      : 0u;
        const uint32_t dst_limit =
            t.initial_size > count ? (t.initial_size - count + 1) : 1u;
        if (EmitBoundedIndex(ctx, t.is_table64, dst_limit, sub_depth, out)) {
          EmitI32Const(ctx, 0, out);
          if (count == 0) {
            EmitI32Const(ctx, 0, out);
          } else if (!EmitBoundedIndex(ctx, false, count + 1, sub_depth, out)) {
            break;
          }
          AppendOpcode(ctx, kOpTableInit, out);
          EncodeU32Leb(ei, out);
          EncodeU32Leb(ti, out);
          guard.Commit();
          ok = true;
        }
        break;
      }
      case TableVoidKind::kElemDrop: {
        std::vector<uint32_t> drop_elems;
        drop_elems.reserve(ctx.analysis.elem_segments.size());
        for (uint32_t ei = 0; ei < ctx.analysis.elem_segments.size(); ++ei) {
          if (!ctx.analysis.elem_segments[ei].is_shared) {
            drop_elems.push_back(ei);
          }
        }
        if (drop_elems.empty()) {
          break;
        }
        const uint32_t ei = ctx.rng.Pick(drop_elems);
        AppendOpcode(ctx, kOpElemDrop, out);
        EncodeU32Leb(ei, out);
        guard.Commit();
        ok = true;
        break;
      }
    }
    if (ok) {
      return true;
    }
    kinds.erase(kinds.begin() + static_cast<ptrdiff_t>(pick));
    weights.erase(weights.begin() + static_cast<ptrdiff_t>(pick));
  }
  return false;
}

}  // namespace detail
}  // namespace wasm
}  // namespace redline
