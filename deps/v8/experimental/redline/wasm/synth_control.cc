// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/synth.h"
#include "experimental/redline/wasm/synth_internal.h"
#include "experimental/redline/wasm/wire_builder.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {
namespace wasm {
namespace detail {

namespace {

REDLINE_TUNABLE(kSynthMaxLocalsForLoop, "wasm.synth.max_locals_for_loop", 49000,
                1, 50000,
                "maximum existing locals before synthesized loops are skipped");
REDLINE_TUNABLE(kSynthMaxMultiValueArity, "wasm.synth.max_multivalue_arity", 4,
                1, 16,
                "maximum parameter or result count for multivalue blocks");
REDLINE_TUNABLE(kSynthBrTableMaxTargets, "wasm.synth.max_br_table_targets", 3,
                1, 16, "maximum non-default targets in synthesized br_table");
REDLINE_TUNABLE(kSynthTryTableThrowChance, "wasm.synth.try_table_throw_chance",
                0.75, 0, 1,
                "probability of emitting a conditional throw inside try_table");
REDLINE_TUNABLE(kSynthLoopMaxIters, "wasm.synth.max_loop_iters", 4, 1, 16,
                "maximum iteration bound for synthesized loops");
REDLINE_TUNABLE(kSynthWrapLoopMaxIters, "wasm.synth.max_wrap_loop_iters", 2, 1,
                8, "maximum iteration bound for span-wrapping loops");
REDLINE_TUNABLE(kSynthTrapCallNullChance, "wasm.synth.trap_call_null_chance",
                0.05, 0, 1,
                "probability of skipping the null guard on nullable call_ref");
REDLINE_TUNABLE(kSynthTrapThrowChance, "wasm.synth.trap_throw_chance", 0.02, 0,
                1, "probability of emitting an uncaught throw in void code");
REDLINE_TUNABLE(kSynthWrapBlockWeight, "wasm.synth.wrap_block_weight", 3, 0,
                100, "weight of block wrappers in EmitWrapSpan");
REDLINE_TUNABLE(kSynthWrapIfWeight, "wasm.synth.wrap_if_weight", 3, 0, 100,
                "weight of if/else wrappers in EmitWrapSpan");
REDLINE_TUNABLE(kSynthWrapLoopWeight, "wasm.synth.wrap_loop_weight", 2, 0, 100,
                "weight of bounded loop wrappers in EmitWrapSpan");
REDLINE_TUNABLE(kSynthWrapTryTableWeight, "wasm.synth.wrap_try_table_weight", 2,
                0, 100, "weight of try_table wrappers in EmitWrapSpan");

bool ResultsMatchFn(const ModuleAnalysis& analysis, const FunctionAnalysis& fn,
                    std::span<const ValueType> callee_results) {
  if (callee_results.size() != fn.results.size()) {
    return false;
  }
  for (size_t i = 0; i < callee_results.size(); ++i) {
    if (!analysis.IsSubtypeOf(callee_results[i], fn.results[i])) {
      return false;
    }
  }
  return true;
}

bool MatchesResultRequirement(const ModuleAnalysis& analysis,
                              const FunctionAnalysis& fn,
                              std::span<const ValueType> results,
                              std::optional<ValueType> required_result,
                              bool match_fn_results) {
  if (match_fn_results) {
    return ResultsMatchFn(analysis, fn, results);
  }
  if (required_result.has_value()) {
    return results.size() == 1 &&
           analysis.IsSubtypeOf(results[0], *required_result);
  }
  return true;
}

// Returns true when no function in the module whose canonical type subtypes
// `sig_idx` can reach `fn.index` in the static call graph.
bool IsCallRefSigAcyclicCached(const SynthContext& ctx, uint32_t sig_idx) {
  const ModuleAnalysis& analysis = ctx.analysis;
  if (sig_idx >= analysis.types.size()) {
    Fatal("IsCallRefSigAcyclicCached: signature index out of range");
  }
  const TypeDefInfo& td = analysis.types[sig_idx];
  if (td.kind != TypeDefKind::kFunction || td.is_shared) {
    return false;
  }
  SynthCache& cache = EnsureSynthCache(ctx);
  if (!cache.has_reaching_canons) {
    cache.has_reaching_canons = true;
    if (analysis.function_sig_indices.size() != analysis.num_functions) {
      Fatal("IsCallRefSigAcyclicCached: function signature count mismatch");
    }
    const size_t num_types = analysis.types.size();
    std::vector<uint8_t> visited_type(num_types, 0);
    for (uint32_t fi = 0; fi < analysis.num_functions; ++fi) {
      if (!CanReachFnCached(ctx, fi)) {
        continue;
      }
      uint32_t cur = analysis.function_sig_indices[fi];
      if (cur >= num_types) {
        Fatal("IsCallRefSigAcyclicCached: function signature out of range");
      }
      while (cur < num_types && visited_type[cur] == 0) {
        visited_type[cur] = 1;
        cache.reaching_canon_ids.insert(analysis.types[cur].canonical_id);
        cur = analysis.types[cur].supertype;
      }
    }
    cache.call_ref_sig_acyclic.assign(num_types, -1);
  }
  if (cache.call_ref_sig_acyclic[sig_idx] < 0) {
    cache.call_ref_sig_acyclic[sig_idx] =
        cache.reaching_canon_ids.contains(td.canonical_id) ? 0 : 1;
  }
  return cache.call_ref_sig_acyclic[sig_idx] != 0;
}

const std::vector<uint32_t>& CollectReturnCallDirectCallees(
    const SynthContext& ctx) {
  SynthCache& cache = EnsureSynthCache(ctx);
  if (!cache.has_return_call_direct) {
    cache.has_return_call_direct = true;
    for (uint32_t fi : AnyCalleesCached(ctx)) {
      if (ResultsMatchFn(ctx.analysis, ctx.fn,
                         ctx.analysis.FunctionSig(fi).results)) {
        cache.return_call_direct.push_back(fi);
      }
    }
  }
  return cache.return_call_direct;
}

struct CatchPlan {
  uint8_t kind = 0;
  uint32_t tag_idx = 0;
  std::vector<uint8_t> block_type;
  size_t catch_arity = 0;
};

bool EncodeCatchRefBlockType(const ModuleAnalysis& analysis,
                             std::span<const ValueType> tag_params,
                             std::vector<uint8_t>* out) {
  std::vector<ValueType> types(tag_params.begin(), tag_params.end());
  types.push_back(ValueType::AbstractRef(ValueTypeKind::kExnRef, true));
  if (EncodeModuleBlockType(analysis, {}, types, out)) {
    return true;
  }
  types.back() = ValueType::AbstractRef(ValueTypeKind::kExnRef, false);
  return EncodeModuleBlockType(analysis, {}, types, out);
}

// Picks one valid catch clause plan for `try_table`, giving equal chance to
// every supported catch kind (`catch`, `catch_ref`, `catch_all`,
// `catch_all_ref`).
bool PickCatchPlan(SynthContext& ctx, const std::vector<uint32_t>& valid_tags,
                   CatchPlan* out_plan) {
  std::vector<CatchPlan> catch_plans;
  std::vector<CatchPlan> catch_ref_plans;
  for (uint32_t tag_idx : valid_tags) {
    const TagInfo& tag = ctx.analysis.tags[tag_idx];
    std::vector<uint8_t> bt;
    if (EncodeModuleBlockType(ctx.analysis, {}, tag.params, &bt)) {
      catch_plans.push_back(CatchPlan{kCatchKindCatch, tag_idx, std::move(bt),
                                      tag.params.size()});
    }
    bt.clear();
    if (EncodeCatchRefBlockType(ctx.analysis, tag.params, &bt)) {
      catch_ref_plans.push_back(CatchPlan{
          kCatchKindCatchRef, tag_idx, std::move(bt), tag.params.size() + 1});
    }
  }

  std::vector<uint8_t> available_kinds;
  if (!catch_plans.empty()) {
    available_kinds.push_back(kCatchKindCatch);
  }
  if (!catch_ref_plans.empty()) {
    available_kinds.push_back(kCatchKindCatchRef);
  }
  available_kinds.push_back(kCatchKindCatchAll);
  available_kinds.push_back(kCatchKindCatchAllRef);

  const uint8_t kind = ctx.rng.Pick(available_kinds);
  if (kind == kCatchKindCatch) {
    *out_plan = ctx.rng.Pick(catch_plans);
    return true;
  }
  if (kind == kCatchKindCatchRef) {
    *out_plan = ctx.rng.Pick(catch_ref_plans);
    return true;
  }
  if (kind == kCatchKindCatchAll) {
    out_plan->kind = kCatchKindCatchAll;
    out_plan->tag_idx = 0;
    out_plan->block_type.clear();
    EmitVoidBlockType(&out_plan->block_type);
    out_plan->catch_arity = 0;
    return true;
  }
  out_plan->kind = kCatchKindCatchAllRef;
  out_plan->tag_idx = 0;
  out_plan->block_type.clear();
  if (!EncodeBlockType(ValueType::AbstractRef(ValueTypeKind::kExnRef, true),
                       &out_plan->block_type)) {
    Fatal("PickCatchPlan: failed to encode exnref block type");
  }
  out_plan->catch_arity = 1;
  return true;
}

void AppendTryTableHeader(SynthContext& ctx,
                          std::span<const uint8_t> try_block_type,
                          const CatchPlan& plan, uint32_t label_depth,
                          std::vector<uint8_t>* out) {
  AppendOpcode(ctx, kOpTryTable, out);
  AppendBytes(try_block_type, out);
  EncodeU32Leb(1, out);
  out->push_back(plan.kind);
  if (plan.kind == kCatchKindCatch || plan.kind == kCatchKindCatchRef) {
    EncodeU32Leb(plan.tag_idx, out);
  }
  EncodeU32Leb(label_depth, out);
}

std::vector<ValueType> ClassifiableSubtypesOf(const ModuleAnalysis& analysis,
                                              ValueType sup) {
  std::vector<ValueType> subs;
  std::vector<uint8_t> tmp;
  auto can_add = [&](ValueType cand) -> bool {
    if (!analysis.IsClassifiableRef(cand) || IsBottomRef(cand) ||
        !analysis.IsSubtypeOf(cand, sup)) {
      return false;
    }
    tmp.clear();
    return EncodeHeapType(cand, &tmp);
  };
  auto add_unique = [&](ValueType cand) {
    if (can_add(cand) && std::ranges::find(subs, cand) == subs.end()) {
      subs.push_back(cand);
    }
  };
  add_unique(sup);
  if (sup.nullable) {
    ValueType nn = sup;
    nn.nullable = false;
    add_unique(nn);
  }
  for (ValueTypeKind k :
       {ValueTypeKind::kEqRef, ValueTypeKind::kI31Ref,
        ValueTypeKind::kStructRef, ValueTypeKind::kArrayRef}) {
    add_unique(ValueType::AbstractRef(k, false));
    if (sup.nullable) {
      add_unique(ValueType::AbstractRef(k, true));
    }
  }
  for (uint32_t ti = 0; ti < analysis.types.size(); ++ti) {
    if (sup.IsIndexedRef() && ti == sup.type_index) {
      continue;
    }
    const TypeDefInfo& td = analysis.types[ti];
    if (td.is_shared || td.kind == TypeDefKind::kCont) {
      continue;
    }
    const ValueType non_null = ValueType::IndexedRef(ti, false);
    if (can_add(non_null)) {
      subs.push_back(non_null);
    }
    if (sup.nullable) {
      const ValueType nullable = ValueType::IndexedRef(ti, true);
      if (can_add(nullable)) {
        subs.push_back(nullable);
      }
    }
  }
  return subs;
}

std::vector<ValueType> NullableProbeRefs(const SynthContext& ctx) {
  std::vector<ValueType> pool = {
      ValueType::AbstractRef(ValueTypeKind::kAnyRef, true),
      ValueType::AbstractRef(ValueTypeKind::kFuncRef, true),
      ValueType::AbstractRef(ValueTypeKind::kExternRef, true),
  };
  auto add_unique = [&](ValueType t) {
    if (!t.IsRef() || t.shared || t.exact || IsBottomRef(t)) {
      return;
    }
    t.nullable = true;
    if (std::ranges::find(pool, t) == pool.end()) {
      pool.push_back(t);
    }
  };
  for (const ValueType& t : ctx.fn.params) {
    add_unique(t);
  }
  for (const ValueType& t : ctx.fn.locals) {
    add_unique(t);
  }
  for (uint32_t ti = 0; ti < ctx.analysis.types.size(); ++ti) {
    if (CanAllocStruct(ctx.analysis, ti) || CanAllocArray(ctx.analysis, ti)) {
      add_unique(ValueType::IndexedRef(ti, true));
    }
  }
  return pool;
}

std::vector<uint32_t> CollectMultiValueBlockTypes(
    const ModuleAnalysis& analysis) {
  std::vector<uint32_t> out;
  std::vector<uint8_t> tmp;
  const size_t max_arity =
      static_cast<size_t>(std::max(1, kSynthMaxMultiValueArity.AsInt()));
  for (uint32_t ti = 0; ti < analysis.types.size(); ++ti) {
    const TypeDefInfo& td = analysis.types[ti];
    if (td.kind != TypeDefKind::kFunction || td.is_shared) {
      continue;
    }
    if (td.params.size() > max_arity || td.results.size() > max_arity) {
      continue;
    }
    if (td.params.empty() && td.results.empty()) {
      continue;
    }
    tmp.clear();
    const bool needs_type_index =
        !td.params.empty() || td.results.size() >= 2 ||
        (td.results.size() == 1 && !EncodeBlockType(td.results[0], &tmp));
    if (needs_type_index) {
      out.push_back(ti);
    }
  }
  return out;
}

const std::vector<uint32_t>& MultiValueBlockTypesCached(
    const SynthContext& ctx) {
  SynthCache& cache = EnsureSynthCache(ctx);
  if (!cache.has_multivalue_blocks) {
    cache.has_multivalue_blocks = true;
    cache.multivalue_blocks = CollectMultiValueBlockTypes(ctx.analysis);
  }
  return cache.multivalue_blocks;
}

// Increments `counter_local` and branches to label 0 while the unsigned count
// stays below `iters`. Every corrupted initial value stops in at most
// `iters + 1` steps.
void EmitCounterIncrementAndBranch(SynthContext& ctx, uint32_t counter_local,
                                   int32_t iters, std::vector<uint8_t>* out) {
  AppendOpcode(ctx, kOpLocalGet, out);
  EncodeU32Leb(counter_local, out);
  EmitI32Const(ctx, 1, out);
  AppendOpcode(ctx, kOpI32Add, out);
  AppendOpcode(ctx, kOpLocalTee, out);
  EncodeU32Leb(counter_local, out);
  EmitI32Const(ctx, iters, out);
  AppendOpcode(ctx, kOpI32LtU, out);
  AppendOpcode(ctx, kOpBrIf, out);
  EncodeU32Leb(0, out);
}

}  // namespace

void EmitDrops(SynthContext& ctx, size_t count, std::vector<uint8_t>* out) {
  for (size_t i = 0; i < count; ++i) {
    AppendOpcode(ctx, kOpDrop, out);
  }
}

void EmitVoidBlockType(std::vector<uint8_t>* out) {
  EncodeBlockType(ValueType{ValueTypeKind::kVoid}, out);
}

bool EncodeSingleResultBlockType(const ModuleAnalysis& analysis, ValueType type,
                                 std::vector<uint8_t>* out) {
  if (type.kind == ValueTypeKind::kVoid) {
    EmitVoidBlockType(out);
    return true;
  }
  return EncodeValueType(type, out) ||
         EncodeModuleBlockType(analysis, {}, std::span(&type, 1), out);
}

std::vector<uint32_t> ValidExceptionTags(const ModuleAnalysis& analysis) {
  std::vector<uint32_t> tags;
  for (uint32_t i = 0; i < analysis.tags.size(); ++i) {
    const TagInfo& tag = analysis.tags[i];
    if (!tag.results.empty()) {
      continue;
    }
    if (tag.sig_index >= analysis.types.size()) {
      Fatal("ValidExceptionTags: tag signature index out of range");
    }
    if (analysis.types[tag.sig_index].is_shared) {
      continue;
    }
    tags.push_back(i);
  }
  return tags;
}

const std::vector<uint32_t>& ValidExceptionTagsCached(const SynthContext& ctx) {
  SynthCache& cache = EnsureSynthCache(ctx);
  if (!cache.has_valid_tags) {
    cache.has_valid_tags = true;
    cache.valid_tags = ValidExceptionTags(ctx.analysis);
  }
  return cache.valid_tags;
}

bool EmitTagThrow(SynthContext& ctx, uint32_t tag_idx, int depth,
                  std::vector<uint8_t>* out) {
  const TagInfo& tag = ctx.analysis.tags[tag_idx];
  RollbackGuard guard(ctx, out);
  const int sub_depth = std::max(0, depth - 1);
  for (const ValueType& param : tag.params) {
    if (!EmitValue(ctx, param, sub_depth, out)) {
      return false;
    }
  }
  AppendOpcode(ctx, kOpThrow, out);
  EncodeU32Leb(tag_idx, out);
  guard.Commit();
  return true;
}

bool AllocExtraI32Local(SynthContext& ctx, uint32_t* out_local) {
  if (!CanSynthBoundedLoop(ctx)) {
    return false;
  }
  *out_local = ctx.fn.NumLocals() + (*ctx.extra_i32_locals)++;
  return true;
}

bool CanSynthBoundedLoop(const SynthContext& ctx) {
  const uint32_t max_locals =
      static_cast<uint32_t>(std::max(1, kSynthMaxLocalsForLoop.AsInt()));
  return ctx.extra_i32_locals != nullptr && ctx.site_loop_depth == 0 &&
         ctx.fn.NumLocals() + *ctx.extra_i32_locals < max_locals;
}

const std::vector<CallRefTarget>& CollectCallRefTargets(
    const SynthContext& ctx, std::optional<ValueType> required_result,
    bool match_fn_results) {
  const bool require_strict_proof = match_fn_results || ctx.site_loop_depth > 0;
  SynthCache& cache = EnsureSynthCache(ctx);
  for (const SynthCache::CallRefQuery& entry : cache.call_ref_queries) {
    if (entry.strict == require_strict_proof &&
        entry.match_fn_results == match_fn_results &&
        entry.required_result == required_result) {
      return entry.targets;
    }
  }
  SynthCache::CallRefQuery& entry = cache.call_ref_queries.emplace_back();
  entry.strict = require_strict_proof;
  entry.match_fn_results = match_fn_results;
  entry.required_result = required_result;
  std::vector<CallRefTarget>& out = entry.targets;

  const ModuleAnalysis& analysis = ctx.analysis;
  const FunctionAnalysis& fn = ctx.fn;
  if (analysis.function_sig_indices.size() != analysis.num_functions) {
    Fatal("CollectCallRefTargets: function signature count mismatch");
  }

  for (uint32_t fi : analysis.declared_func_refs) {
    if (fi >= analysis.function_sig_indices.size()) {
      Fatal("CollectCallRefTargets: declared ref function index out of range");
    }
    if (CanReachFnCached(ctx, fi)) {
      continue;
    }
    const uint32_t sig_idx = analysis.function_sig_indices[fi];
    if (sig_idx >= analysis.types.size()) {
      Fatal("CollectCallRefTargets: declared ref signature out of range");
    }
    const TypeDefInfo& td = analysis.types[sig_idx];
    if (td.kind != TypeDefKind::kFunction || td.is_shared) {
      continue;
    }
    if (!MatchesResultRequirement(analysis, fn, td.results, required_result,
                                  match_fn_results)) {
      continue;
    }
    out.push_back(CallRefTarget{true, false, false, fi, sig_idx});
  }

  // Tail calls and calls inside loops require a static proof that no external
  // funcref can reach `fn.index`.
  if (require_strict_proof && analysis.has_external_funcref_source) {
    return out;
  }

  const uint32_t num_locals = fn.NumLocals();
  for (uint32_t i = 0; i < num_locals; ++i) {
    if (require_strict_proof && i < fn.params.size()) {
      continue;
    }
    const ValueType lt = fn.LocalType(i);
    if (i >= fn.params.size() && !lt.IsDefaultable()) {
      continue;
    }
    if (!lt.IsIndexedRef() || lt.shared || lt.exact ||
        !IsCallRefSigAcyclicCached(ctx, lt.type_index)) {
      continue;
    }
    const TypeDefInfo& td = analysis.types[lt.type_index];
    if (!MatchesResultRequirement(analysis, fn, td.results, required_result,
                                  match_fn_results)) {
      continue;
    }
    out.push_back(CallRefTarget{false, false, lt.nullable, i, lt.type_index});
  }
  for (uint32_t i = 0; i < analysis.globals.size(); ++i) {
    const GlobalInfo& g = analysis.globals[i];
    if (require_strict_proof && (g.is_imported || g.is_exported)) {
      continue;
    }
    const ValueType gt = g.type;
    if (!gt.IsIndexedRef() || gt.shared || gt.exact ||
        !IsCallRefSigAcyclicCached(ctx, gt.type_index)) {
      continue;
    }
    const TypeDefInfo& td = analysis.types[gt.type_index];
    if (!MatchesResultRequirement(analysis, fn, td.results, required_result,
                                  match_fn_results)) {
      continue;
    }
    out.push_back(CallRefTarget{false, true, gt.nullable, i, gt.type_index});
  }
  return out;
}

void EmitCallRefSource(SynthContext& ctx, const CallRefTarget& target,
                       std::vector<uint8_t>* out) {
  if (target.is_declared_func) {
    AppendOpcode(ctx, kOpRefFunc, out);
  } else if (target.is_global) {
    AppendOpcode(ctx, kOpGlobalGet, out);
  } else {
    AppendOpcode(ctx, kOpLocalGet, out);
  }
  EncodeU32Leb(target.index, out);
}

const std::vector<CallIndirectTarget>& CollectCallIndirectTargets(
    const SynthContext& ctx, std::optional<ValueType> required_result,
    bool match_fn_results) {
  SynthCache& cache = EnsureSynthCache(ctx);
  for (const SynthCache::CallIndirectQuery& entry :
       cache.call_indirect_queries) {
    if (entry.match_fn_results == match_fn_results &&
        entry.required_result == required_result) {
      return entry.targets;
    }
  }
  SynthCache::CallIndirectQuery& entry =
      cache.call_indirect_queries.emplace_back();
  entry.match_fn_results = match_fn_results;
  entry.required_result = required_result;
  std::vector<CallIndirectTarget>& out = entry.targets;

  const ModuleAnalysis& analysis = ctx.analysis;
  const FunctionAnalysis& fn = ctx.fn;
  if (analysis.function_sig_indices.size() != analysis.num_functions) {
    Fatal("CollectCallIndirectTargets: function signature count mismatch");
  }
  const ValueType funcref = ValueType::AbstractRef(ValueTypeKind::kFuncRef);

  for (uint32_t ti = 0; ti < analysis.tables.size(); ++ti) {
    const TableInfo& table = analysis.tables[ti];
    if (table.is_shared || !table.slots_immutable() ||
        !analysis.IsSubtypeOf(table.element_type, funcref)) {
      continue;
    }
    for (const TableSlotInfo& slot_info : table.known_func_slots) {
      if (slot_info.func_index >= analysis.function_sig_indices.size()) {
        Fatal("CollectCallIndirectTargets: slot function index out of range");
      }
      if (CanReachFnCached(ctx, slot_info.func_index)) {
        continue;
      }
      const uint32_t sig_idx =
          analysis.function_sig_indices[slot_info.func_index];
      if (sig_idx >= analysis.types.size()) {
        Fatal("CollectCallIndirectTargets: slot signature index out of range");
      }
      const TypeDefInfo& td = analysis.types[sig_idx];
      if (td.kind != TypeDefKind::kFunction || td.is_shared) {
        continue;
      }
      if (!MatchesResultRequirement(analysis, fn, td.results, required_result,
                                    match_fn_results)) {
        continue;
      }
      out.push_back(CallIndirectTarget{ti, slot_info.slot, sig_idx,
                                       table.is_table64, slot_info.func_index});
    }
  }
  return out;
}

bool EmitInnerLoop(SynthContext& ctx, ValueType type, int depth,
                   std::vector<uint8_t>* out) {
  if (!CanSynthBoundedLoop(ctx)) {
    return false;
  }
  std::vector<uint8_t> bt;
  if (!EncodeSingleResultBlockType(ctx.analysis, type, &bt)) {
    return false;
  }
  RollbackGuard guard(ctx, out);
  const uint32_t counter = ctx.fn.NumLocals() + (*ctx.extra_i32_locals)++;
  const int max_iters = std::max(1, kSynthLoopMaxIters.AsInt());
  const int32_t iters =
      1 + static_cast<int32_t>(ctx.rng.Index(static_cast<size_t>(max_iters)));
  const int sub_depth = std::max(0, depth - 1);

  EmitI32Const(ctx, 0, out);
  AppendOpcode(ctx, kOpLocalSet, out);
  EncodeU32Leb(counter, out);

  AppendOpcode(ctx, kOpLoop, out);
  AppendBytes(bt, out);
  {
    LoopDepthGuard loop_guard(ctx);
    if (sub_depth > 0 && ctx.rng.Coin()) {
      EmitVoidSequence(ctx, sub_depth, out);
    }
    EmitCounterIncrementAndBranch(ctx, counter, iters, out);
    if (!EmitValue(ctx, type, sub_depth, out)) {
      return false;
    }
  }
  AppendOpcode(ctx, kOpEnd, out);
  guard.Commit();
  return true;
}

bool EmitVoidLoop(SynthContext& ctx, int depth, std::vector<uint8_t>* out) {
  if (!CanSynthBoundedLoop(ctx)) {
    return false;
  }
  RollbackGuard guard(ctx, out);
  const uint32_t counter = ctx.fn.NumLocals() + (*ctx.extra_i32_locals)++;
  const int max_iters = std::max(1, kSynthLoopMaxIters.AsInt());
  const int32_t iters =
      1 + static_cast<int32_t>(ctx.rng.Index(static_cast<size_t>(max_iters)));
  const int sub_depth = std::max(0, depth - 1);

  EmitI32Const(ctx, 0, out);
  AppendOpcode(ctx, kOpLocalSet, out);
  EncodeU32Leb(counter, out);

  AppendOpcode(ctx, kOpLoop, out);
  EmitVoidBlockType(out);
  {
    LoopDepthGuard loop_guard(ctx);
    if (!EmitVoidSequence(ctx, sub_depth, out)) {
      AppendOpcode(ctx, kOpNop, out);
    }
    EmitCounterIncrementAndBranch(ctx, counter, iters, out);
  }
  AppendOpcode(ctx, kOpEnd, out);
  guard.Commit();
  return true;
}

bool EmitInnerBranch(SynthContext& ctx, ValueType type, int depth,
                     std::vector<uint8_t>* out) {
  std::vector<uint8_t> bt;
  if (!EncodeSingleResultBlockType(ctx.analysis, type, &bt)) {
    return false;
  }
  const int sub_depth = std::max(0, depth - 1);
  const size_t kind = ctx.rng.Index(3);
  RollbackGuard guard(ctx, out);

  if (kind == 0) {
    // `block (result T) <val> br 0 end`
    AppendOpcode(ctx, kOpBlock, out);
    AppendBytes(bt, out);
    if (!EmitValue(ctx, type, sub_depth, out)) {
      return false;
    }
    AppendOpcode(ctx, kOpBr, out);
    EncodeU32Leb(0, out);
    AppendOpcode(ctx, kOpEnd, out);
  } else if (kind == 1) {
    // `block (result T) <val> <cond> br_if 0 drop <val> end`
    AppendOpcode(ctx, kOpBlock, out);
    AppendBytes(bt, out);
    if (!EmitValue(ctx, type, sub_depth, out) ||
        !EmitValue(ctx, ValueType::I32(), sub_depth, out)) {
      return false;
    }
    AppendOpcode(ctx, kOpBrIf, out);
    EncodeU32Leb(0, out);
    AppendOpcode(ctx, kOpDrop, out);
    if (!EmitValue(ctx, type, sub_depth, out)) {
      return false;
    }
    AppendOpcode(ctx, kOpEnd, out);
  } else {
    // Two nested blocks with identical type and a `br_table` targeting both.
    const size_t max_targets =
        static_cast<size_t>(std::max(1, kSynthBrTableMaxTargets.AsInt()));
    const uint32_t table_count =
        1 + static_cast<uint32_t>(ctx.rng.Index(max_targets));
    std::vector<uint32_t> targets(table_count + 1);
    for (uint32_t& t : targets) {
      t = ctx.rng.Coin() ? 0u : 1u;
    }
    // Guarantee label 0 is reachable so the outer tail has no unreachable gap.
    targets[ctx.rng.Index(targets.size())] = 0u;
    targets[(ctx.rng.Index(targets.size()) + 1) % targets.size()] = 1u;
    if (std::ranges::find(targets, 0u) == targets.end()) {
      targets[0] = 0u;
    }

    AppendOpcode(ctx, kOpBlock, out);
    AppendBytes(bt, out);
    AppendOpcode(ctx, kOpBlock, out);
    AppendBytes(bt, out);
    if (!EmitValue(ctx, type, sub_depth, out) ||
        !EmitValue(ctx, ValueType::I32(), sub_depth, out)) {
      return false;
    }
    AppendOpcode(ctx, kOpBrTable, out);
    EncodeU32Leb(table_count, out);
    for (uint32_t t : targets) {
      EncodeU32Leb(t, out);
    }
    AppendOpcode(ctx, kOpEnd, out);
    AppendOpcode(ctx, kOpDrop, out);
    if (!EmitValue(ctx, type, sub_depth, out)) {
      return false;
    }
    AppendOpcode(ctx, kOpEnd, out);
  }

  guard.Commit();
  return true;
}

bool EmitVoidBranch(SynthContext& ctx, int depth, std::vector<uint8_t>* out) {
  const int sub_depth = std::max(0, depth - 1);
  const size_t kind = ctx.rng.Index(3);
  RollbackGuard guard(ctx, out);

  if (kind == 0) {
    // `block <stmt> br 0 end`
    AppendOpcode(ctx, kOpBlock, out);
    EmitVoidBlockType(out);
    if (sub_depth > 0 && ctx.rng.Coin()) {
      EmitVoidSequence(ctx, sub_depth, out);
    }
    AppendOpcode(ctx, kOpBr, out);
    EncodeU32Leb(0, out);
    AppendOpcode(ctx, kOpEnd, out);
  } else if (kind == 1) {
    // `block <cond> br_if 0 <stmt> end`
    AppendOpcode(ctx, kOpBlock, out);
    EmitVoidBlockType(out);
    if (!EmitValue(ctx, ValueType::I32(), sub_depth, out)) {
      return false;
    }
    AppendOpcode(ctx, kOpBrIf, out);
    EncodeU32Leb(0, out);
    if (!EmitVoidSequence(ctx, sub_depth, out)) {
      AppendOpcode(ctx, kOpNop, out);
    }
    AppendOpcode(ctx, kOpEnd, out);
  } else {
    // Two nested void blocks with a `br_table` targeting both.
    const size_t max_targets =
        static_cast<size_t>(std::max(1, kSynthBrTableMaxTargets.AsInt()));
    const uint32_t table_count =
        1 + static_cast<uint32_t>(ctx.rng.Index(max_targets));
    std::vector<uint32_t> targets(table_count + 1);
    for (uint32_t& t : targets) {
      t = ctx.rng.Coin() ? 0u : 1u;
    }
    targets[0] = 0u;
    targets.back() = 1u;

    AppendOpcode(ctx, kOpBlock, out);
    EmitVoidBlockType(out);
    AppendOpcode(ctx, kOpBlock, out);
    EmitVoidBlockType(out);
    if (!EmitValue(ctx, ValueType::I32(), sub_depth, out)) {
      return false;
    }
    AppendOpcode(ctx, kOpBrTable, out);
    EncodeU32Leb(table_count, out);
    for (uint32_t t : targets) {
      EncodeU32Leb(t, out);
    }
    AppendOpcode(ctx, kOpEnd, out);
    if (sub_depth > 0 && ctx.rng.Coin()) {
      EmitVoidSequence(ctx, sub_depth, out);
    }
    AppendOpcode(ctx, kOpEnd, out);
  }

  guard.Commit();
  return true;
}

bool HasMultiValueBlockType(const ModuleAnalysis& analysis) {
  return !CollectMultiValueBlockTypes(analysis).empty();
}

bool HasMultiValueBlockTypeCached(const SynthContext& ctx) {
  return !MultiValueBlockTypesCached(ctx).empty();
}

bool EmitVoidMultiValueBlock(SynthContext& ctx, int depth,
                             std::vector<uint8_t>* out) {
  const std::vector<uint32_t>& types = MultiValueBlockTypesCached(ctx);
  if (types.empty()) {
    return false;
  }
  const uint32_t ti = ctx.rng.Pick(types);
  const TypeDefInfo& td = ctx.analysis.types[ti];
  std::vector<uint8_t> bt;
  if (!EncodeModuleBlockType(ctx.analysis, td.params, td.results, &bt)) {
    return false;
  }
  const int sub_depth = std::max(0, depth - 1);
  RollbackGuard guard(ctx, out);

  for (const ValueType& p : td.params) {
    if (!EmitValue(ctx, p, sub_depth, out)) {
      return false;
    }
  }
  if (ctx.rng.Coin()) {
    AppendOpcode(ctx, kOpBlock, out);
    AppendBytes(bt, out);
    EmitDrops(ctx, td.params.size(), out);
    for (const ValueType& r : td.results) {
      if (!EmitValue(ctx, r, sub_depth, out)) {
        return false;
      }
    }
    if (ctx.rng.Coin() && EmitValue(ctx, ValueType::I32(), sub_depth, out)) {
      AppendOpcode(ctx, kOpBrIf, out);
      EncodeU32Leb(0, out);
    }
    AppendOpcode(ctx, kOpEnd, out);
  } else {
    if (!EmitValue(ctx, ValueType::I32(), sub_depth, out)) {
      return false;
    }
    AppendOpcode(ctx, kOpIf, out);
    AppendBytes(bt, out);
    EmitDrops(ctx, td.params.size(), out);
    for (const ValueType& r : td.results) {
      if (!EmitValue(ctx, r, sub_depth, out)) {
        return false;
      }
    }
    AppendOpcode(ctx, kOpElse, out);
    EmitDrops(ctx, td.params.size(), out);
    for (const ValueType& r : td.results) {
      if (!EmitValue(ctx, r, sub_depth, out)) {
        return false;
      }
    }
    AppendOpcode(ctx, kOpEnd, out);
  }
  EmitDrops(ctx, td.results.size(), out);
  guard.Commit();
  return true;
}

bool EmitVoidReturn(SynthContext& ctx, int depth, std::vector<uint8_t>* out) {
  const int sub_depth = std::max(0, depth - 1);
  RollbackGuard guard(ctx, out);
  if (!EmitValue(ctx, ValueType::I32(), sub_depth, out)) {
    return false;
  }
  AppendOpcode(ctx, kOpIf, out);
  EmitVoidBlockType(out);
  for (const ValueType& r : ctx.fn.results) {
    if (!EmitValue(ctx, r, sub_depth, out)) {
      return false;
    }
  }
  AppendOpcode(ctx, kOpReturn, out);
  AppendOpcode(ctx, kOpEnd, out);
  guard.Commit();
  return true;
}

bool EmitInnerRefBranch(SynthContext& ctx, ValueType type, int depth,
                        std::vector<uint8_t>* out) {
  std::vector<uint8_t> bt;
  if (!EncodeSingleResultBlockType(ctx.analysis, type, &bt)) {
    return false;
  }
  enum class RefBrKind : uint8_t {
    kOnNull,
    kOnNonNull,
    kOnCast,
    kOnCastFail,
  };
  std::vector<RefBrKind> kinds = {RefBrKind::kOnNull};
  std::vector<uint8_t> type_ht;
  const bool can_ref = type.IsRef() && !type.shared && !type.exact &&
                       !IsBottomRef(type) && EncodeHeapType(type, &type_ht);
  if (can_ref) {
    kinds.push_back(RefBrKind::kOnNonNull);
    if (ctx.analysis.IsClassifiableRef(type)) {
      kinds.push_back(RefBrKind::kOnCast);
      kinds.push_back(RefBrKind::kOnCastFail);
    }
  }

  const int sub_depth = std::max(0, depth - 1);
  while (!kinds.empty()) {
    const size_t pick = ctx.rng.Index(kinds.size());
    const RefBrKind kind = kinds[pick];
    RollbackGuard guard(ctx, out);
    bool ok = false;

    if (kind == RefBrKind::kOnNull) {
      const std::vector<ValueType> probes = NullableProbeRefs(ctx);
      const ValueType probe = ctx.rng.Pick(probes);
      AppendOpcode(ctx, kOpBlock, out);
      AppendBytes(bt, out);
      if (EmitValue(ctx, type, sub_depth, out) &&
          EmitValue(ctx, probe, sub_depth, out)) {
        AppendOpcode(ctx, kOpBrOnNull, out);
        EncodeU32Leb(0, out);
        AppendOpcode(ctx, kOpDrop, out);
        AppendOpcode(ctx, kOpEnd, out);
        ok = true;
      }
    } else if (kind == RefBrKind::kOnNonNull) {
      ValueType nullable_src = type;
      nullable_src.nullable = true;
      AppendOpcode(ctx, kOpBlock, out);
      AppendBytes(bt, out);
      if (EmitValue(ctx, nullable_src, sub_depth, out)) {
        AppendOpcode(ctx, kOpBrOnNonNull, out);
        EncodeU32Leb(0, out);
        if (EmitValue(ctx, type, sub_depth, out)) {
          AppendOpcode(ctx, kOpEnd, out);
          ok = true;
        }
      }
    } else if (kind == RefBrKind::kOnCast) {
      std::vector<ValueType> src_cands = StrictSupertypesOf(ctx.analysis, type);
      src_cands.push_back(type);
      ValueType src_type = ctx.rng.Pick(src_cands);
      if (!src_type.nullable && ctx.rng.Coin()) {
        src_type.nullable = true;
      }
      std::vector<uint8_t> src_ht;
      if (ctx.analysis.IsSubtypeOf(type, src_type) &&
          EncodeHeapType(src_type, &src_ht)) {
        AppendOpcode(ctx, kOpBlock, out);
        AppendBytes(bt, out);
        if (EmitValue(ctx, src_type, sub_depth, out)) {
          const uint8_t flags =
              (src_type.nullable ? kBrOnCastSrcNullable : 0u) |
              (type.nullable ? kBrOnCastResNullable : 0u);
          AppendOpcode(ctx, kOpBrOnCast, out);
          out->push_back(flags);
          EncodeU32Leb(0, out);
          AppendBytes(src_ht, out);
          AppendBytes(type_ht, out);
          AppendOpcode(ctx, kOpDrop, out);
          if (EmitValue(ctx, type, sub_depth, out)) {
            AppendOpcode(ctx, kOpEnd, out);
            ok = true;
          }
        }
      }
    } else {
      const std::vector<ValueType> targets =
          ClassifiableSubtypesOf(ctx.analysis, type);
      if (!targets.empty()) {
        const ValueType target_type = ctx.rng.Pick(targets);
        std::vector<uint8_t> target_ht;
        if (EncodeHeapType(target_type, &target_ht)) {
          AppendOpcode(ctx, kOpBlock, out);
          AppendBytes(bt, out);
          if (EmitValue(ctx, type, sub_depth, out)) {
            const uint8_t flags =
                (type.nullable ? kBrOnCastSrcNullable : 0u) |
                (target_type.nullable ? kBrOnCastResNullable : 0u);
            AppendOpcode(ctx, kOpBrOnCastFail, out);
            out->push_back(flags);
            EncodeU32Leb(0, out);
            AppendBytes(type_ht, out);
            AppendBytes(target_ht, out);
            AppendOpcode(ctx, kOpEnd, out);
            ok = true;
          }
        }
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

bool EmitVoidRefBranch(SynthContext& ctx, int depth,
                       std::vector<uint8_t>* out) {
  const int sub_depth = std::max(0, depth - 1);
  const size_t kind = ctx.rng.Index(4);
  RollbackGuard guard(ctx, out);

  if (kind == 0) {
    // `block <probe_ref> br_on_null 0 drop end`
    const std::vector<ValueType> probes = NullableProbeRefs(ctx);
    const ValueType probe = ctx.rng.Pick(probes);
    AppendOpcode(ctx, kOpBlock, out);
    EmitVoidBlockType(out);
    if (!EmitValue(ctx, probe, sub_depth, out)) {
      return false;
    }
    AppendOpcode(ctx, kOpBrOnNull, out);
    EncodeU32Leb(0, out);
    AppendOpcode(ctx, kOpDrop, out);
    AppendOpcode(ctx, kOpEnd, out);
    guard.Commit();
    return true;
  }

  if (kind == 1) {
    // `block (result r) <val r> br_on_non_null 0 ref.null r end drop`
    const ValueType refs[] = {
        ValueType::AbstractRef(ValueTypeKind::kAnyRef, true),
        ValueType::AbstractRef(ValueTypeKind::kFuncRef, true),
        ValueType::AbstractRef(ValueTypeKind::kExternRef, true),
    };
    const ValueType r = refs[ctx.rng.Index(3)];
    std::vector<uint8_t> bt;
    std::vector<uint8_t> ht;
    if (!EncodeBlockType(r, &bt) || !EncodeHeapType(r, &ht)) {
      return false;
    }
    AppendOpcode(ctx, kOpBlock, out);
    AppendBytes(bt, out);
    if (!EmitValue(ctx, r, sub_depth, out)) {
      return false;
    }
    AppendOpcode(ctx, kOpBrOnNonNull, out);
    EncodeU32Leb(0, out);
    AppendOpcode(ctx, kOpRefNull, out);
    AppendBytes(ht, out);
    AppendOpcode(ctx, kOpEnd, out);
    AppendOpcode(ctx, kOpDrop, out);
    guard.Commit();
    return true;
  }

  // `br_on_cast` (kind == 2) or `br_on_cast_fail` (kind == 3).
  // Use a single-byte abstract supertype (`anyref` or `funcref`) as the block
  // result so both the taken branch and fallthrough match without extra drops.
  const ValueType src_type =
      (!ctx.analysis.declared_func_refs.empty() && ctx.rng.Coin())
          ? ValueType::AbstractRef(ValueTypeKind::kFuncRef, true)
          : ValueType::AbstractRef(ValueTypeKind::kAnyRef, true);
  const std::vector<ValueType> targets =
      ClassifiableSubtypesOf(ctx.analysis, src_type);
  if (targets.empty()) {
    return false;
  }
  const ValueType target_type = ctx.rng.Pick(targets);
  std::vector<uint8_t> bt;
  std::vector<uint8_t> src_ht;
  std::vector<uint8_t> target_ht;
  if (!EncodeBlockType(src_type, &bt) || !EncodeHeapType(src_type, &src_ht) ||
      !EncodeHeapType(target_type, &target_ht)) {
    return false;
  }

  AppendOpcode(ctx, kOpBlock, out);
  AppendBytes(bt, out);
  if (!EmitValue(ctx, src_type, sub_depth, out)) {
    return false;
  }
  const uint8_t flags = (src_type.nullable ? kBrOnCastSrcNullable : 0u) |
                        (target_type.nullable ? kBrOnCastResNullable : 0u);
  AppendOpcode(ctx, kind == 2 ? kOpBrOnCast : kOpBrOnCastFail, out);
  out->push_back(flags);
  EncodeU32Leb(0, out);
  AppendBytes(src_ht, out);
  AppendBytes(target_ht, out);
  AppendOpcode(ctx, kOpEnd, out);
  AppendOpcode(ctx, kOpDrop, out);
  guard.Commit();
  return true;
}

bool HasSafeCallRef(const SynthContext& ctx, ValueType result_type) {
  std::optional<ValueType> req;
  if (result_type.kind != ValueTypeKind::kVoid) {
    req = result_type;
  }
  return !CollectCallRefTargets(ctx, req, false).empty();
}

bool EmitCallParams(SynthContext& ctx, std::optional<uint32_t> callee,
                    std::span<const ValueType> params, int depth,
                    std::vector<uint8_t>* out) {
  if (callee.has_value() && ctx.allow_pure_builtins &&
      AreBuiltinCallsEnabled() &&
      ctx.analysis.IsPureCompileTimeBuiltin(*callee)) {
    return EmitBuiltinCallArgs(ctx, *callee, depth, out);
  }
  for (const ValueType& p : params) {
    if (!EmitValue(ctx, p, depth, out)) {
      return false;
    }
  }
  return true;
}

bool EmitInnerCallRef(SynthContext& ctx, ValueType type, int depth,
                      std::vector<uint8_t>* out) {
  const std::vector<CallRefTarget>& targets =
      CollectCallRefTargets(ctx, type, false);
  if (targets.empty()) {
    return false;
  }
  const CallRefTarget target = ctx.rng.Pick(targets);
  const TypeDefInfo& td = ctx.analysis.types[target.sig_idx];
  const std::optional<uint32_t> known_callee =
      target.is_declared_func ? std::optional<uint32_t>(target.index)
                              : std::nullopt;
  const int sub_depth = std::max(0, depth - 1);
  RollbackGuard guard(ctx, out);

  // Evaluate call arguments before the null check so argument side effects on
  // locals or globals cannot invalidate the non-null guarantee before
  // `call_ref`.
  if (!EmitCallParams(ctx, known_callee, td.params, sub_depth, out)) {
    return false;
  }
  const bool guard_null =
      target.is_nullable && !ctx.rng.Chance(kSynthTrapCallNullChance());
  if (guard_null) {
    EmitCallRefSource(ctx, target, out);
    AppendOpcode(ctx, kOpRefIsNull, out);
    AppendOpcode(ctx, kOpIf, out);
    EncodeI64Leb(static_cast<int64_t>(target.sig_idx), out);
    EmitDrops(ctx, td.params.size(), out);
    if (!EmitValue(ctx, td.results[0], sub_depth, out)) {
      return false;
    }
    AppendOpcode(ctx, kOpElse, out);
    EmitCallRefSource(ctx, target, out);
    AppendOpcode(ctx, kOpCallRef, out);
    EncodeU32Leb(target.sig_idx, out);
    AppendOpcode(ctx, kOpEnd, out);
  } else {
    EmitCallRefSource(ctx, target, out);
    AppendOpcode(ctx, kOpCallRef, out);
    EncodeU32Leb(target.sig_idx, out);
  }
  guard.Commit();
  return true;
}

bool EmitVoidCallRef(SynthContext& ctx, int depth, std::vector<uint8_t>* out) {
  const std::vector<CallRefTarget>& targets =
      CollectCallRefTargets(ctx, std::nullopt, false);
  if (targets.empty()) {
    return false;
  }
  const CallRefTarget target = ctx.rng.Pick(targets);
  const TypeDefInfo& td = ctx.analysis.types[target.sig_idx];
  const std::optional<uint32_t> known_callee =
      target.is_declared_func ? std::optional<uint32_t>(target.index)
                              : std::nullopt;
  const int sub_depth = std::max(0, depth - 1);
  RollbackGuard guard(ctx, out);

  if (!EmitCallParams(ctx, known_callee, td.params, sub_depth, out)) {
    return false;
  }
  const bool guard_null =
      target.is_nullable && !ctx.rng.Chance(kSynthTrapCallNullChance());
  if (guard_null) {
    EmitCallRefSource(ctx, target, out);
    AppendOpcode(ctx, kOpRefIsNull, out);
    AppendOpcode(ctx, kOpIf, out);
    EncodeI64Leb(static_cast<int64_t>(target.sig_idx), out);
    EmitDrops(ctx, td.params.size(), out);
    for (const ValueType& r : td.results) {
      if (!EmitValue(ctx, r, sub_depth, out)) {
        return false;
      }
    }
    AppendOpcode(ctx, kOpElse, out);
    EmitCallRefSource(ctx, target, out);
    AppendOpcode(ctx, kOpCallRef, out);
    EncodeU32Leb(target.sig_idx, out);
    AppendOpcode(ctx, kOpEnd, out);
  } else {
    EmitCallRefSource(ctx, target, out);
    AppendOpcode(ctx, kOpCallRef, out);
    EncodeU32Leb(target.sig_idx, out);
  }
  EmitDrops(ctx, td.results.size(), out);
  guard.Commit();
  return true;
}

bool HasSafeCallIndirect(const SynthContext& ctx, ValueType result_type) {
  std::optional<ValueType> req;
  if (result_type.kind != ValueTypeKind::kVoid) {
    req = result_type;
  }
  return !CollectCallIndirectTargets(ctx, req, false).empty();
}

bool EmitInnerCallIndirect(SynthContext& ctx, ValueType type, int depth,
                           std::vector<uint8_t>* out) {
  const std::vector<CallIndirectTarget>& targets =
      CollectCallIndirectTargets(ctx, type, false);
  if (targets.empty()) {
    return false;
  }
  const CallIndirectTarget target = ctx.rng.Pick(targets);
  const TypeDefInfo& td = ctx.analysis.types[target.sig_idx];
  const int sub_depth = std::max(0, depth - 1);
  RollbackGuard guard(ctx, out);

  if (!EmitCallParams(ctx, target.func_index, td.params, sub_depth, out)) {
    return false;
  }
  if (target.is_table64) {
    EmitI64Const(ctx, static_cast<int64_t>(target.slot), out);
  } else {
    EmitI32Const(ctx, static_cast<int32_t>(target.slot), out);
  }
  AppendOpcode(ctx, kOpCallIndirect, out);
  EncodeU32Leb(target.sig_idx, out);
  EncodeU32Leb(target.table_idx, out);
  guard.Commit();
  return true;
}

bool EmitVoidCallIndirect(SynthContext& ctx, int depth,
                          std::vector<uint8_t>* out) {
  const std::vector<CallIndirectTarget>& targets =
      CollectCallIndirectTargets(ctx, std::nullopt, false);
  if (targets.empty()) {
    return false;
  }
  const CallIndirectTarget target = ctx.rng.Pick(targets);
  const TypeDefInfo& td = ctx.analysis.types[target.sig_idx];
  const int sub_depth = std::max(0, depth - 1);
  RollbackGuard guard(ctx, out);

  if (!EmitCallParams(ctx, target.func_index, td.params, sub_depth, out)) {
    return false;
  }
  if (target.is_table64) {
    EmitI64Const(ctx, static_cast<int64_t>(target.slot), out);
  } else {
    EmitI32Const(ctx, static_cast<int32_t>(target.slot), out);
  }
  AppendOpcode(ctx, kOpCallIndirect, out);
  EncodeU32Leb(target.sig_idx, out);
  EncodeU32Leb(target.table_idx, out);
  EmitDrops(ctx, td.results.size(), out);
  guard.Commit();
  return true;
}

bool HasSafeReturnCall(const SynthContext& ctx) {
  return !CollectReturnCallDirectCallees(ctx).empty() ||
         !CollectCallRefTargets(ctx, std::nullopt, true).empty() ||
         !CollectCallIndirectTargets(ctx, std::nullopt, true).empty();
}

bool EmitVoidReturnCall(SynthContext& ctx, int depth,
                        std::vector<uint8_t>* out) {
  enum class TailKind : uint8_t { kDirect, kRef, kIndirect };
  const std::vector<uint32_t>& direct = CollectReturnCallDirectCallees(ctx);
  const std::vector<CallRefTarget>& refs =
      CollectCallRefTargets(ctx, std::nullopt, true);
  const std::vector<CallIndirectTarget>& indirects =
      CollectCallIndirectTargets(ctx, std::nullopt, true);

  std::vector<TailKind> kinds;
  if (!direct.empty()) {
    kinds.push_back(TailKind::kDirect);
  }
  if (!refs.empty()) {
    kinds.push_back(TailKind::kRef);
  }
  if (!indirects.empty()) {
    kinds.push_back(TailKind::kIndirect);
  }
  if (kinds.empty()) {
    return false;
  }

  const int sub_depth = std::max(0, depth - 1);
  while (!kinds.empty()) {
    const size_t pick = ctx.rng.Index(kinds.size());
    const TailKind kind = kinds[pick];
    RollbackGuard guard(ctx, out);
    bool ok = false;

    if (EmitValue(ctx, ValueType::I32(), sub_depth, out)) {
      AppendOpcode(ctx, kOpIf, out);
      EmitVoidBlockType(out);

      if (kind == TailKind::kDirect) {
        const uint32_t callee = ctx.rng.Pick(direct);
        const FunctionSigInfo& sig = ctx.analysis.FunctionSig(callee);
        ok = EmitCallParams(ctx, callee, sig.params, sub_depth, out);
        if (ok) {
          AppendOpcode(ctx, kOpReturnCall, out);
          EncodeU32Leb(callee, out);
        }
      } else if (kind == TailKind::kRef) {
        const CallRefTarget target = ctx.rng.Pick(refs);
        const TypeDefInfo& td = ctx.analysis.types[target.sig_idx];
        const std::optional<uint32_t> known_callee =
            target.is_declared_func ? std::optional<uint32_t>(target.index)
                                    : std::nullopt;
        const bool guard_null =
            target.is_nullable && !ctx.rng.Chance(kSynthTrapCallNullChance());
        ok = EmitCallParams(ctx, known_callee, td.params, sub_depth, out);
        if (ok) {
          if (guard_null) {
            EmitCallRefSource(ctx, target, out);
            AppendOpcode(ctx, kOpRefIsNull, out);
            AppendOpcode(ctx, kOpI32Eqz, out);
            AppendOpcode(ctx, kOpIf, out);
            EncodeI64Leb(static_cast<int64_t>(target.sig_idx), out);
            EmitCallRefSource(ctx, target, out);
            AppendOpcode(ctx, kOpReturnCallRef, out);
            EncodeU32Leb(target.sig_idx, out);
            AppendOpcode(ctx, kOpElse, out);
            EmitDrops(ctx, td.params.size(), out);
            for (const ValueType& r : td.results) {
              if (!EmitValue(ctx, r, sub_depth, out)) {
                ok = false;
                break;
              }
            }
            if (ok) {
              AppendOpcode(ctx, kOpEnd, out);
              EmitDrops(ctx, td.results.size(), out);
            }
          } else {
            EmitCallRefSource(ctx, target, out);
            AppendOpcode(ctx, kOpReturnCallRef, out);
            EncodeU32Leb(target.sig_idx, out);
          }
        }
      } else {
        const CallIndirectTarget target = ctx.rng.Pick(indirects);
        const TypeDefInfo& td = ctx.analysis.types[target.sig_idx];
        ok = EmitCallParams(ctx, target.func_index, td.params, sub_depth, out);
        if (ok) {
          if (target.is_table64) {
            EmitI64Const(ctx, static_cast<int64_t>(target.slot), out);
          } else {
            EmitI32Const(ctx, static_cast<int32_t>(target.slot), out);
          }
          AppendOpcode(ctx, kOpReturnCallIndirect, out);
          EncodeU32Leb(target.sig_idx, out);
          EncodeU32Leb(target.table_idx, out);
        }
      }

      if (ok) {
        AppendOpcode(ctx, kOpEnd, out);
        guard.Commit();
        return true;
      }
    }
    kinds.erase(kinds.begin() + static_cast<ptrdiff_t>(pick));
  }
  return false;
}

bool HasExceptionSupport(const SynthContext& ctx) {
  return CanUseExnRef(ctx) && !ValidExceptionTags(ctx.analysis).empty();
}

bool HasExceptionSupportCached(const SynthContext& ctx) {
  return CanUseExnRef(ctx) && !ValidExceptionTagsCached(ctx).empty();
}

bool EmitInnerTryTable(SynthContext& ctx, ValueType type, int depth,
                       std::vector<uint8_t>* out) {
  TopLevelEhScope eh_root(ctx);
  if (!CanUseExnRef(ctx)) {
    return false;
  }
  const std::vector<uint32_t>& valid_tags = ValidExceptionTagsCached(ctx);
  if (valid_tags.empty()) {
    return false;
  }
  std::vector<uint8_t> res_bt;
  if (!EncodeSingleResultBlockType(ctx.analysis, type, &res_bt)) {
    return false;
  }
  CatchPlan plan;
  if (!PickCatchPlan(ctx, valid_tags, &plan)) {
    return false;
  }
  const int sub_depth = std::max(0, depth - 1);
  const uint32_t throw_tag =
      (plan.kind == kCatchKindCatch || plan.kind == kCatchKindCatchRef)
          ? plan.tag_idx
          : ctx.rng.Pick(valid_tags);
  RollbackGuard guard(ctx, out);
  ctx.eh_flavor = EhFlavor::kExnRef;

  // `block (result T) { block <catch_bt> { try_table (result T) (<catch> 0)
  //   <cond throw>; <val T> end; br 1 } <drops>; <val T> }`
  AppendOpcode(ctx, kOpBlock, out);
  AppendBytes(res_bt, out);
  AppendOpcode(ctx, kOpBlock, out);
  AppendBytes(plan.block_type, out);
  AppendTryTableHeader(ctx, res_bt, plan, 0, out);

  if (ctx.rng.Chance(kSynthTryTableThrowChance())) {
    RollbackGuard throw_guard(ctx, out);
    if (EmitValue(ctx, ValueType::I32(), sub_depth, out)) {
      AppendOpcode(ctx, kOpIf, out);
      EmitVoidBlockType(out);
      if (EmitTagThrow(ctx, throw_tag, sub_depth, out)) {
        AppendOpcode(ctx, kOpEnd, out);
        throw_guard.Commit();
      }
    }
  }
  if (!EmitValue(ctx, type, sub_depth, out)) {
    return false;
  }
  AppendOpcode(ctx, kOpEnd, out);
  AppendOpcode(ctx, kOpBr, out);
  EncodeU32Leb(1, out);
  AppendOpcode(ctx, kOpEnd, out);
  EmitDrops(ctx, plan.catch_arity, out);
  if (!EmitValue(ctx, type, sub_depth, out)) {
    return false;
  }
  AppendOpcode(ctx, kOpEnd, out);
  guard.Commit();
  return true;
}

bool EmitVoidTryTable(SynthContext& ctx, int depth, std::vector<uint8_t>* out) {
  TopLevelEhScope eh_root(ctx);
  if (!CanUseExnRef(ctx)) {
    return false;
  }
  const std::vector<uint32_t>& valid_tags = ValidExceptionTagsCached(ctx);
  if (valid_tags.empty()) {
    return false;
  }
  const int sub_depth = std::max(0, depth - 1);

  // Rare uncaught conditional `throw`.
  if (ctx.rng.Chance(kSynthTrapThrowChance())) {
    RollbackGuard guard(ctx, out);
    ctx.eh_flavor = EhFlavor::kExnRef;
    const uint32_t tag_idx = ctx.rng.Pick(valid_tags);
    if (!EmitValue(ctx, ValueType::I32(), sub_depth, out)) {
      return false;
    }
    AppendOpcode(ctx, kOpIf, out);
    EmitVoidBlockType(out);
    if (!EmitTagThrow(ctx, tag_idx, sub_depth, out)) {
      return false;
    }
    AppendOpcode(ctx, kOpEnd, out);
    guard.Commit();
    return true;
  }

  CatchPlan plan;
  if (!PickCatchPlan(ctx, valid_tags, &plan)) {
    return false;
  }
  const uint32_t throw_tag =
      (plan.kind == kCatchKindCatch || plan.kind == kCatchKindCatchRef)
          ? plan.tag_idx
          : ctx.rng.Pick(valid_tags);

  std::vector<uint8_t> void_bt;
  EmitVoidBlockType(&void_bt);
  RollbackGuard guard(ctx, out);
  ctx.eh_flavor = EhFlavor::kExnRef;

  auto emit_body = [&]() -> bool {
    if (ctx.rng.Chance(kSynthTryTableThrowChance())) {
      RollbackGuard throw_guard(ctx, out);
      if (EmitValue(ctx, ValueType::I32(), sub_depth, out)) {
        AppendOpcode(ctx, kOpIf, out);
        EmitVoidBlockType(out);
        if (EmitTagThrow(ctx, throw_tag, sub_depth, out)) {
          AppendOpcode(ctx, kOpEnd, out);
          throw_guard.Commit();
          return true;
        }
      }
    }
    return EmitVoidSequence(ctx, sub_depth, out);
  };

  if (plan.catch_arity == 0) {
    AppendOpcode(ctx, kOpBlock, out);
    AppendBytes(void_bt, out);
    AppendTryTableHeader(ctx, void_bt, plan, 0, out);
    if (!emit_body()) {
      AppendOpcode(ctx, kOpNop, out);
    }
    AppendOpcode(ctx, kOpEnd, out);
    AppendOpcode(ctx, kOpEnd, out);
  } else {
    AppendOpcode(ctx, kOpBlock, out);
    AppendBytes(void_bt, out);
    AppendOpcode(ctx, kOpBlock, out);
    AppendBytes(plan.block_type, out);
    AppendTryTableHeader(ctx, void_bt, plan, 0, out);
    if (!emit_body()) {
      AppendOpcode(ctx, kOpNop, out);
    }
    AppendOpcode(ctx, kOpEnd, out);
    AppendOpcode(ctx, kOpBr, out);
    EncodeU32Leb(1, out);
    AppendOpcode(ctx, kOpEnd, out);
    EmitDrops(ctx, plan.catch_arity, out);
    AppendOpcode(ctx, kOpEnd, out);
  }

  guard.Commit();
  return true;
}

}  // namespace detail

bool EmitWrapSpan(SynthContext& ctx, std::span<const uint8_t> span_bytes,
                  std::span<const ValueType> params,
                  std::span<const ValueType> results,
                  bool span_contains_loop_or_call, int depth,
                  std::vector<uint8_t>* out) {
  detail::TopLevelEhScope eh_root(ctx);
  if (span_bytes.empty()) {
    return false;
  }
  std::vector<uint8_t> bt;
  if (!EncodeModuleBlockType(ctx.analysis, params, results, &bt)) {
    return false;
  }

  enum class WrapKind : uint8_t {
    kBlock,
    kIf,
    kLoop,
    kTryTable,
  };
  std::vector<WrapKind> kinds;
  std::vector<double> weights;
  auto add = [&](WrapKind k, double w) {
    if (w > 0.0) {
      kinds.push_back(k);
      weights.push_back(w);
    }
  };
  add(WrapKind::kBlock, detail::kSynthWrapBlockWeight());
  add(WrapKind::kIf, detail::kSynthWrapIfWeight());
  if (params.empty() && !span_contains_loop_or_call &&
      detail::CanSynthBoundedLoop(ctx)) {
    add(WrapKind::kLoop, detail::kSynthWrapLoopWeight());
  }
  if (params.empty() && detail::CanUseExnRef(ctx)) {
    add(WrapKind::kTryTable, detail::kSynthWrapTryTableWeight());
  }

  const int sub_depth = std::max(0, depth - 1);
  while (!kinds.empty()) {
    const size_t pick = ctx.rng.Weighted(weights);
    const WrapKind kind = kinds[pick];
    detail::RollbackGuard guard(ctx, out);
    bool ok = false;

    switch (kind) {
      case WrapKind::kBlock: {
        detail::AppendOpcode(ctx, kOpBlock, out);
        AppendBytes(bt, out);
        AppendBytes(span_bytes, out);
        if (ctx.rng.Coin()) {
          detail::AppendOpcode(ctx, kOpBr, out);
          EncodeU32Leb(0, out);
        }
        detail::AppendOpcode(ctx, kOpEnd, out);
        ok = true;
        break;
      }
      case WrapKind::kIf: {
        if (!EmitValue(ctx, ValueType::I32(), sub_depth, out)) {
          break;
        }
        detail::AppendOpcode(ctx, kOpIf, out);
        AppendBytes(bt, out);
        if (params.empty() && results.empty()) {
          AppendBytes(span_bytes, out);
          if (ctx.rng.Coin()) {
            detail::AppendOpcode(ctx, kOpElse, out);
            if (!EmitVoidSequence(ctx, sub_depth, out)) {
              detail::AppendOpcode(ctx, kOpNop, out);
            }
          }
          detail::AppendOpcode(ctx, kOpEnd, out);
          ok = true;
          break;
        }
        const bool same_io =
            params.size() == results.size() &&
            std::equal(params.begin(), params.end(), results.begin());
        auto emit_alt = [&]() -> bool {
          if (same_io && ctx.rng.Coin()) {
            return true;
          }
          detail::RollbackGuard alt_guard(ctx, out);
          detail::EmitDrops(ctx, params.size(), out);
          for (const ValueType& r : results) {
            if (!EmitValue(ctx, r, sub_depth, out)) {
              return same_io;
            }
          }
          alt_guard.Commit();
          return true;
        };
        if (ctx.rng.Coin()) {
          AppendBytes(span_bytes, out);
          detail::AppendOpcode(ctx, kOpElse, out);
          ok = emit_alt();
        } else {
          ok = emit_alt();
          if (ok) {
            detail::AppendOpcode(ctx, kOpElse, out);
            AppendBytes(span_bytes, out);
          }
        }
        if (ok) {
          detail::AppendOpcode(ctx, kOpEnd, out);
        }
        break;
      }
      case WrapKind::kLoop: {
        const uint32_t counter = ctx.fn.NumLocals() + (*ctx.extra_i32_locals)++;
        const int max_iters =
            std::max(1, detail::kSynthWrapLoopMaxIters.AsInt());
        const int32_t iters =
            1 +
            static_cast<int32_t>(ctx.rng.Index(static_cast<size_t>(max_iters)));
        detail::EmitI32Const(ctx, 0, out);
        detail::AppendOpcode(ctx, kOpLocalSet, out);
        EncodeU32Leb(counter, out);
        if (results.empty()) {
          detail::AppendOpcode(ctx, kOpLoop, out);
          detail::EmitVoidBlockType(out);
          AppendBytes(span_bytes, out);
          detail::EmitCounterIncrementAndBranch(ctx, counter, iters, out);
          detail::AppendOpcode(ctx, kOpEnd, out);
        } else {
          detail::AppendOpcode(ctx, kOpBlock, out);
          AppendBytes(bt, out);
          detail::AppendOpcode(ctx, kOpLoop, out);
          AppendBytes(bt, out);
          AppendBytes(span_bytes, out);
          detail::AppendOpcode(ctx, kOpLocalGet, out);
          EncodeU32Leb(counter, out);
          detail::EmitI32Const(ctx, 1, out);
          detail::AppendOpcode(ctx, kOpI32Add, out);
          detail::AppendOpcode(ctx, kOpLocalTee, out);
          EncodeU32Leb(counter, out);
          detail::EmitI32Const(ctx, iters, out);
          detail::AppendOpcode(ctx, kOpI32GeU, out);
          detail::AppendOpcode(ctx, kOpBrIf, out);
          EncodeU32Leb(1, out);
          detail::EmitDrops(ctx, results.size(), out);
          detail::AppendOpcode(ctx, kOpBr, out);
          EncodeU32Leb(0, out);
          detail::AppendOpcode(ctx, kOpEnd, out);
          detail::AppendOpcode(ctx, kOpEnd, out);
        }
        ok = true;
        break;
      }
      case WrapKind::kTryTable: {
        ctx.eh_flavor = EhFlavor::kExnRef;
        const std::vector<uint32_t>& valid_tags =
            detail::ValidExceptionTagsCached(ctx);
        detail::CatchPlan plan;
        if (!detail::PickCatchPlan(ctx, valid_tags, &plan)) {
          break;
        }
        if (results.empty()) {
          if (plan.catch_arity == 0) {
            detail::AppendOpcode(ctx, kOpBlock, out);
            AppendBytes(bt, out);
            detail::AppendTryTableHeader(ctx, bt, plan, 0, out);
            AppendBytes(span_bytes, out);
            detail::AppendOpcode(ctx, kOpEnd, out);
            detail::AppendOpcode(ctx, kOpEnd, out);
          } else {
            detail::AppendOpcode(ctx, kOpBlock, out);
            AppendBytes(bt, out);
            detail::AppendOpcode(ctx, kOpBlock, out);
            AppendBytes(plan.block_type, out);
            detail::AppendTryTableHeader(ctx, bt, plan, 0, out);
            AppendBytes(span_bytes, out);
            detail::AppendOpcode(ctx, kOpEnd, out);
            detail::AppendOpcode(ctx, kOpBr, out);
            EncodeU32Leb(1, out);
            detail::AppendOpcode(ctx, kOpEnd, out);
            detail::EmitDrops(ctx, plan.catch_arity, out);
            detail::AppendOpcode(ctx, kOpEnd, out);
          }
          ok = true;
        } else {
          detail::AppendOpcode(ctx, kOpBlock, out);
          AppendBytes(bt, out);
          detail::AppendOpcode(ctx, kOpBlock, out);
          AppendBytes(plan.block_type, out);
          detail::AppendTryTableHeader(ctx, bt, plan, 0, out);
          AppendBytes(span_bytes, out);
          detail::AppendOpcode(ctx, kOpEnd, out);
          detail::AppendOpcode(ctx, kOpBr, out);
          EncodeU32Leb(1, out);
          detail::AppendOpcode(ctx, kOpEnd, out);
          detail::EmitDrops(ctx, plan.catch_arity, out);
          ok = true;
          for (const ValueType& r : results) {
            if (!EmitValue(ctx, r, sub_depth, out)) {
              ok = false;
              break;
            }
          }
          if (ok) {
            detail::AppendOpcode(ctx, kOpEnd, out);
          }
        }
        break;
      }
    }

    if (ok) {
      guard.Commit();
      return true;
    }
    kinds.erase(kinds.begin() + static_cast<ptrdiff_t>(pick));
    weights.erase(weights.begin() + static_cast<ptrdiff_t>(pick));
  }
  return false;
}

}  // namespace wasm
}  // namespace redline
