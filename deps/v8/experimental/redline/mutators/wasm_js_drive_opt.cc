// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/mutators/wasm_drive_helpers.h"
#include "experimental/redline/mutators/wasm_js_drive_internal.h"
#include "experimental/redline/wasm/typing.h"

namespace redline {

namespace {

using fast::BinaryOp;
using fast::Expression;
using fast::Node;
using fast::Statement;
using fast::Tree;
using fast::UnaryOp;
using fast::VariableKind;
using fast::WasmBytesLiteral;
using wasm_drive::BindPrototypeCall;
using wasm_drive::BuildCompileOptionsExpr;
using wasm_drive::BuiltImportObject;
using wasm_drive::CapturedRef;
using wasm_drive::CollectWasmProgramStats;
using wasm_drive::CompileOptionsInfo;
using wasm_drive::DetectCompileOptions;
using wasm_drive::ExceedsWasmProgramLimits;
using wasm_drive::GuardedTry;
using wasm_drive::IfFunctionGuard;
using wasm_drive::IsInsideWorkerCallback;
using wasm_drive::IsJsCompatibleValueType;
using wasm_drive::JsValuePool;
using wasm_drive::MakeI64;
using wasm_drive::MakeLimitValue;
using wasm_drive::MakeNullProtoObject;
using wasm_drive::MakeNum;
using wasm_drive::MakeSafeExportsVar;
using wasm_drive::MakeU64BigInt;
using wasm_drive::MaybeGcStmt;
using wasm_drive::OwnPropAccess;
using wasm_drive::ResolveTargetBinding;
using wasm_drive::RuntimeImportOptions;
using wasm_drive::SharedResourceBinding;
using wasm_drive::TargetBinding;
using wasm_drive::WasmProgramLimits;
using wasm_drive::WasmProgramStats;
using wasm_js_drive::BindExportedFunctions;
using wasm_js_drive::BoundFuncExport;
using wasm_js_drive::BuildHasD8PropExpr;
using wasm_js_drive::BuildRuntimeImports;
using wasm_js_drive::CaptureExportedRefGlobals;
using wasm_js_drive::CollectExportedFunctions;
using wasm_js_drive::DriveState;
using wasm_js_drive::EmitFreshInstance;
using wasm_js_drive::EmitGcObjectJsOps;
using wasm_js_drive::FindFirstRefResult;
using wasm_js_drive::GcChance;
using wasm_js_drive::GrowDelta;
using wasm_js_drive::ImportBuildOptions;
using wasm_js_drive::MakeCallFnStmt;
using wasm_js_drive::MaxExports;
using wasm_js_drive::MaxProgramModules;
using wasm_js_drive::MaxResources;
using wasm_js_drive::MaybeEmitCodeLogging;
using wasm_js_drive::PickPreferredCallable;

// Optimized JS caller tunables.
REDLINE_TUNABLE(kOptMaxExports, "mutators.WasmJsDrive.max_opt_exports", 2, 1, 8,
                "maximum exported functions wrapped in opt_caller mode");
REDLINE_TUNABLE(kOptInlineBodyBytes,
                "mutators.WasmJsDrive.max_opt_inline_body_bytes", 30, 0, 512,
                "maximum Wasm body bytes preferred for Wasm-into-JS inlining");
REDLINE_TUNABLE(kOptLoopMinIters, "mutators.WasmJsDrive.opt_loop_min_iters", 2,
                1, 64, "minimum loop iterations inside an optimized JS caller");
REDLINE_TUNABLE(kOptLoopMaxIters, "mutators.WasmJsDrive.max_opt_loop_iters", 6,
                1, 128,
                "maximum loop iterations inside an optimized JS caller");
REDLINE_TUNABLE(kOptWarmupCalls, "mutators.WasmJsDrive.opt_warmup_calls", 2, 1,
                32, "warmup calls of the JS caller before optimization");
REDLINE_TUNABLE(kOptMaglevChance, "mutators.WasmJsDrive.opt_maglev_chance", 0.8,
                0.0, 1.0,
                "probability of optimizing the JS caller with Maglev");
REDLINE_TUNABLE(kOptDeoptChance, "mutators.WasmJsDrive.opt_deopt_chance", 0.5,
                0.0, 1.0, "probability of a shape-changing post-opt call");

// Tiering and deopt drive tunables.
REDLINE_TUNABLE(kTierWarmupMin, "mutators.WasmJsDrive.tier_warmup_min", 4, 1,
                200, "minimum warmup calls per export in tier_drive mode");
REDLINE_TUNABLE(kTierWarmupMax, "mutators.WasmJsDrive.max_tier_warmup_calls",
                16, 1, 500,
                "maximum warmup calls per export in tier_drive mode");
REDLINE_TUNABLE(kTierPostCalls, "mutators.WasmJsDrive.tier_post_calls", 3, 1,
                64, "calls with changed shapes after tier-up");
REDLINE_TUNABLE(kTierTriggerChance, "mutators.WasmJsDrive.tier_trigger_chance",
                0.4, 0.0, 1.0,
                "probability of calling %WasmTriggerTierUpForTesting");
REDLINE_TUNABLE(kTierDebugChance, "mutators.WasmJsDrive.tier_debug_chance", 0.0,
                0.0, 1.0,
                "probability of running a paired debug tier-down cycle");
REDLINE_TUNABLE(kTierCodeGcChance, "mutators.WasmJsDrive.tier_code_gc_chance",
                0.35, 0.0, 1.0,
                "probability of calling %FlushLiftoffCode and code GC");
REDLINE_TUNABLE(
    kTierWrapperChance, "mutators.WasmJsDrive.wrapper_tierup_chance", 0.0, 0.0,
    1.0, "probability to run counted loops for wrapper and Wasm tier-up");
REDLINE_TUNABLE(kTierWrapperCalls, "mutators.WasmJsDrive.wrapper_tierup_calls",
                1024, 64, 4096,
                "call iterations for unoptimized wrapper and Wasm tier-up");

// Collects distinct known table slots across module tables.
std::vector<uint32_t> CollectKnownTableSlots(
    const wasm::ModuleAnalysis& analysis) {
  std::vector<uint32_t> slots;
  for (const wasm::TableInfo& ti : analysis.tables) {
    for (const wasm::TableSlotInfo& si : ti.known_func_slots) {
      if (std::ranges::find(slots, si.slot) == slots.end()) {
        slots.push_back(si.slot);
      }
    }
  }
  return slots;
}

}  // namespace

namespace wasm_js_drive {

// Mode 1: Maglev and TurboFan optimized JS caller driving JS-to-Wasm wrapper
// inlining and Wasm-into-JS body inlining.
bool EmitOptCallerMode(DriveState& ds, const TargetBinding& binding,
                       const CompileOptionsInfo& compile_opts,
                       std::vector<Statement*>* out, std::string* detail) {
  Tree* t = ds.tree();
  Random& r = ds.rng();
  MaybeEmitCodeLogging(ds, out);

  std::string_view exports_var = binding.existing_exports_var;
  if (exports_var.empty()) {
    BuiltImportObject built =
        BuildRuntimeImports(ds, compile_opts, ImportBuildOptions{});
    for (Statement* s : built.setup_stmts) {
      out->push_back(s);
    }
    std::string_view mod_var;
    EmitFreshInstance(ds, binding.bytes_var, compile_opts, false,
                      built.import_obj_var, &mod_var, &exports_var, out);
  } else {
    exports_var = MakeSafeExportsVar(ds.b, exports_var, out);
  }

  CaptureExportedRefGlobals(ds, exports_var, out);
  std::vector<BoundFuncExport> all_funcs =
      CollectExportedFunctions(ds.analysis);
  if (all_funcs.empty()) {
    return false;
  }
  BindExportedFunctions(ds, exports_var, &all_funcs, out);

  // Rank candidates: Tier A (small inlineable body), Tier B
  // (wrapper-inlineable), Tier C (other JS-callable exports).
  const uint32_t max_inline_bytes =
      static_cast<uint32_t>(kOptInlineBodyBytes.AsInt());
  std::vector<size_t> tier_a;
  std::vector<size_t> tier_b;
  std::vector<size_t> tier_c;
  for (size_t i = 0; i < all_funcs.size(); ++i) {
    const BoundFuncExport& bf = all_funcs[i];
    if (!ds.IsCallableSignature(bf.sig)) {
      continue;
    }
    if (bf.is_defined && bf.can_inline_wrapper &&
        bf.body_size <= max_inline_bytes) {
      tier_a.push_back(i);
    } else if (bf.is_defined && bf.can_inline_wrapper) {
      tier_b.push_back(i);
    } else {
      tier_c.push_back(i);
    }
  }
  if (tier_a.empty() && tier_b.empty() && tier_c.empty()) {
    return false;
  }

  // Pick up to `kOptMaxExports` distinct exports across tiers.
  const size_t max_targets = static_cast<size_t>(kOptMaxExports.AsInt());
  std::vector<size_t> picked;
  auto pick_from = [&](std::vector<size_t>& pool) {
    while (picked.size() < max_targets && !pool.empty()) {
      const size_t pos = r.Index(pool.size());
      picked.push_back(pool[pos]);
      pool.erase(pool.begin() + static_cast<ptrdiff_t>(pos));
    }
  };
  pick_from(tier_a);
  pick_from(tier_b);
  pick_from(tier_c);

  const int loop_lo = kOptLoopMinIters.AsInt();
  const int loop_hi = std::max(loop_lo, kOptLoopMaxIters.AsInt());
  const int warmup_calls = kOptWarmupCalls.AsInt();

  for (size_t idx : picked) {
    const BoundFuncExport& bf = all_funcs[idx];
    std::string_view wrap_name = ds.b.FreshName("wopt");
    std::string_view param_name = ds.b.FreshName("x");
    std::string_view acc_name = ds.b.FreshName("acc");
    std::string_view iter_name = ds.b.FreshName("i");

    bool uses_numeric_param = false;
    std::vector<Expression*> call_args;
    call_args.reserve(bf.sig.params.size());
    for (const wasm::ValueType& pt : bf.sig.params) {
      if (!uses_numeric_param && (pt.kind == wasm::ValueTypeKind::kI32 ||
                                  pt.kind == wasm::ValueTypeKind::kF32 ||
                                  pt.kind == wasm::ValueTypeKind::kF64)) {
        call_args.push_back(mk::Id(t, param_name));
        uses_numeric_param = true;
      } else if (pt.kind == wasm::ValueTypeKind::kI64) {
        call_args.push_back(
            mk::Call(t, mk::Id(t, "BigInt"), {mk::Id(t, iter_name)}));
      } else if (pt.IsNumeric()) {
        call_args.push_back(mk::Id(t, iter_name));
      } else {
        call_args.push_back(ds.MakeTypedArg(pt));
      }
    }

    // Keep the Wasm call outside any inner `try/catch` so TurboFan and
    // Turbolev allow Wasm-into-JS body inlining.
    Expression* call_expr =
        mk::Call(t, mk::Id(t, bf.var_name), std::move(call_args));
    Statement* step =
        mk::ExprStmt(t, mk::Assign(t, mk::Id(t, acc_name), call_expr));
    const int iters = static_cast<int>(r.Range(loop_lo, loop_hi));
    Statement* loop =
        mk::CountedLoop(t, iter_name, mk::Num(t, static_cast<double>(iters)),
                        mk::Block(t, {step}));
    Expression* wrap_fn =
        mk::Function(t, "", {param_name},
                     {mk::Let(t, acc_name, mk::Num(t, 0)), loop,
                      mk::Return(t, mk::Id(t, acc_name))});

    std::vector<Statement*> driver;
    driver.push_back(mk::Const(t, wrap_name, wrap_fn));
    if (ds.natives) {
      driver.push_back(
          mk::ExprStmt(t, mk::Native(t, "PrepareFunctionForOptimization",
                                     {mk::Id(t, wrap_name)})));
    }
    for (int w = 0; w < warmup_calls; ++w) {
      driver.push_back(GuardedTry(
          ds.b, {mk::ExprStmt(
                    t, mk::Call(t, mk::Id(t, wrap_name),
                                {mk::Num(t, static_cast<double>(w + 1))}))}));
    }
    if (ds.natives && r.Chance(kOptMaglevChance())) {
      driver.push_back(mk::ExprStmt(t, mk::Native(t, "OptimizeMaglevOnNextCall",
                                                  {mk::Id(t, wrap_name)})));
      driver.push_back(GuardedTry(
          ds.b, {mk::ExprStmt(
                    t, mk::Call(t, mk::Id(t, wrap_name), {mk::Num(t, 3)}))}));
    }
    if (ds.natives) {
      driver.push_back(mk::ExprStmt(
          t,
          mk::Native(t, "OptimizeFunctionOnNextCall", {mk::Id(t, wrap_name)})));
      driver.push_back(GuardedTry(
          ds.b, {mk::ExprStmt(
                    t, mk::Call(t, mk::Id(t, wrap_name), {mk::Num(t, 4)}))}));
    }
    if (r.Chance(kOptDeoptChance())) {
      Expression* alt_arg = nullptr;
      if (uses_numeric_param && ds.natives) {
        std::vector<Statement*> vo_body = {
            mk::ExprStmt(
                t, mk::Native(t, "DeoptimizeFunction", {mk::Id(t, wrap_name)})),
            mk::Return(t, mk::Num(t, 5)),
        };
        alt_arg = mk::Object(
            t, {mk::Method(t, "valueOf",
                           mk::Function(t, "", {}, std::move(vo_body)))});
      } else {
        alt_arg = mk::Num(t, 1.5);
      }
      driver.push_back(GuardedTry(
          ds.b,
          {mk::ExprStmt(t, mk::Call(t, mk::Id(t, wrap_name), {alt_arg}))}));
    }

    out->push_back(IfFunctionGuard(t, bf.var_name, std::move(driver)));
  }

  if (r.Chance(GcChance())) {
    out->push_back(MaybeGcStmt(ds.b));
  }
  *detail =
      StringPrintf("WasmJsDrive opt-caller (%zu export(s))", picked.size());
  return true;
}

// Mode 2: multi-call warmup loop, producer-consumer GC chaining, tier-up,
// changed argument shapes for deopt and paired debug tier-down.
bool EmitTierDriveMode(DriveState& ds, const TargetBinding& binding,
                       const CompileOptionsInfo& compile_opts,
                       std::vector<Statement*>* out, std::string* detail) {
  Tree* t = ds.tree();
  Random& r = ds.rng();
  MaybeEmitCodeLogging(ds, out);

  std::string_view exports_var = binding.existing_exports_var;
  if (exports_var.empty()) {
    BuiltImportObject built =
        BuildRuntimeImports(ds, compile_opts, ImportBuildOptions{});
    for (Statement* s : built.setup_stmts) {
      out->push_back(s);
    }
    std::string_view mod_var;
    EmitFreshInstance(ds, binding.bytes_var, compile_opts, false,
                      built.import_obj_var, &mod_var, &exports_var, out);
  } else {
    exports_var = MakeSafeExportsVar(ds.b, exports_var, out);
  }

  CaptureExportedRefGlobals(ds, exports_var, out);
  std::vector<BoundFuncExport> all_funcs =
      CollectExportedFunctions(ds.analysis);
  if (all_funcs.empty()) {
    return false;
  }
  BindExportedFunctions(ds, exports_var, &all_funcs, out);

  // Order producers (exports returning a reference type) first so consumers can
  // pass captured WasmGC values back into Wasm.
  std::vector<size_t> order;
  order.reserve(all_funcs.size());
  for (size_t i = 0; i < all_funcs.size(); ++i) {
    if (FindFirstRefResult(all_funcs[i].sig, ds.analysis) != SIZE_MAX) {
      order.push_back(i);
    }
  }
  for (size_t i = 0; i < all_funcs.size(); ++i) {
    if (FindFirstRefResult(all_funcs[i].sig, ds.analysis) == SIZE_MAX) {
      order.push_back(i);
    }
  }

  const std::vector<uint32_t> known_slots = CollectKnownTableSlots(ds.analysis);
  const size_t max_exports = static_cast<size_t>(MaxExports());
  const int warm_lo = kTierWarmupMin.AsInt();
  const int warm_hi = std::max(warm_lo, kTierWarmupMax.AsInt());
  const int post_calls = kTierPostCalls.AsInt();
  const bool want_wrapper_loop =
      kTierWrapperChance() > 0.0 && r.Chance(kTierWrapperChance());
  size_t wrapper_import_idx = SIZE_MAX;
  size_t wrapper_multi_idx = SIZE_MAX;
  size_t wrapper_fallback_idx = SIZE_MAX;
  if (want_wrapper_loop) {
    size_t planned = 0;
    for (size_t idx : order) {
      if (planned >= max_exports) {
        break;
      }
      const BoundFuncExport& cand = all_funcs[idx];
      if (!ds.IsCallableSignature(cand.sig)) {
        continue;
      }
      ++planned;
      if (wrapper_fallback_idx == SIZE_MAX) {
        wrapper_fallback_idx = idx;
      }
      if (wrapper_import_idx == SIZE_MAX &&
          cand.func_index < ds.analysis.func_reaches_all.size() &&
          ds.analysis.func_reaches_all[cand.func_index] != 0) {
        wrapper_import_idx = idx;
      }
      if (wrapper_multi_idx == SIZE_MAX && cand.sig.results.size() > 1) {
        wrapper_multi_idx = idx;
      }
    }
  }

  std::vector<size_t> driven;
  for (size_t idx : order) {
    if (driven.size() >= max_exports) {
      break;
    }
    const BoundFuncExport& bf = all_funcs[idx];
    if (!ds.IsCallableSignature(bf.sig)) {
      continue;
    }
    driven.push_back(idx);

    const size_t ref_res_idx = FindFirstRefResult(bf.sig, ds.analysis);
    std::string_view capture_var;
    if (ref_res_idx != SIZE_MAX) {
      capture_var = ds.b.FreshName("wgc");
      out->push_back(mk::Let(t, capture_var, mk::Null(t)));
    }

    auto build_raw_call_stmts =
        [&](std::vector<Expression*> args) -> std::vector<Statement*> {
      Expression* call = mk::Call(t, mk::Id(t, bf.var_name), std::move(args));
      if (capture_var.empty()) {
        return {mk::ExprStmt(t, call)};
      }
      if (bf.sig.results.size() == 1) {
        return {mk::ExprStmt(t, mk::Assign(t, mk::Id(t, capture_var), call))};
      }
      std::string_view res_var = ds.b.FreshName("wres");
      return {
          mk::Const(t, res_var, call),
          mk::ExprStmt(
              t, mk::Assign(
                     t, mk::Id(t, capture_var),
                     mk::Index(t, mk::Id(t, res_var),
                               mk::Num(t, static_cast<double>(ref_res_idx))))),
      };
    };
    auto make_call_stmt = [&](std::vector<Expression*> args) -> Statement* {
      return GuardedTry(ds.b, build_raw_call_stmts(std::move(args)));
    };

    const int64_t warm_slot =
        !known_slots.empty() ? static_cast<int64_t>(known_slots[0]) : -1;
    const int warm_iters = static_cast<int>(r.Range(warm_lo, warm_hi));
    const bool use_wrapper_loop =
        want_wrapper_loop &&
        ((wrapper_import_idx != SIZE_MAX && idx == wrapper_import_idx) ||
         (wrapper_multi_idx != SIZE_MAX && idx == wrapper_multi_idx) ||
         (wrapper_import_idx == SIZE_MAX && wrapper_multi_idx == SIZE_MAX &&
          idx == wrapper_fallback_idx));
    const int loop_iters =
        use_wrapper_loop ? kTierWrapperCalls.AsInt() : warm_iters;
    Statement* loop_body =
        use_wrapper_loop
            ? static_cast<Statement*>(
                  mk::Try(t,
                          build_raw_call_stmts(
                              ds.MakeArgsForSig(bf.sig, false, warm_slot)),
                          ds.b.FreshName("e"), {mk::Break(t)}))
            : make_call_stmt(ds.MakeArgsForSig(bf.sig, false, warm_slot));
    std::string_view iter = ds.b.FreshName("i");
    std::vector<Statement*> fn_steps;
    fn_steps.push_back(
        mk::CountedLoop(t, iter, mk::Num(t, static_cast<double>(loop_iters)),
                        mk::Block(t, {loop_body})));

    if (ds.natives && bf.is_defined) {
      if (r.Chance(kTierTriggerChance())) {
        fn_steps.push_back(
            mk::ExprStmt(t, mk::Native(t, "WasmTriggerTierUpForTesting",
                                       {mk::Id(t, bf.var_name)})));
      }
      fn_steps.push_back(mk::ExprStmt(
          t, mk::Native(t, "WasmTierUpFunction", {mk::Id(t, bf.var_name)})));
    }

    // Call again with changed argument shapes (including different known table
    // slots) so speculative `call_indirect` and `call_ref` optimizations see a
    // shape change.
    for (int c = 0; c < post_calls; ++c) {
      int64_t alt_slot = -1;
      if (known_slots.size() > 1) {
        alt_slot =
            static_cast<int64_t>(known_slots[1 + (static_cast<size_t>(c) %
                                                  (known_slots.size() - 1))]);
      } else if (!known_slots.empty()) {
        alt_slot = static_cast<int64_t>(known_slots[0]) + 1;
      }
      fn_steps.push_back(
          make_call_stmt(ds.MakeArgsForSig(bf.sig, true, alt_slot)));
    }

    out->push_back(IfFunctionGuard(t, bf.var_name, std::move(fn_steps)));
    if (!capture_var.empty()) {
      ds.gc_refs.push_back(
          CapturedRef{capture_var, bf.sig.results[ref_res_idx]});
    }
  }

  if (driven.empty()) {
    return false;
  }

  // Run one paired tier-down and re-tier cycle across the first driven export.
  const BoundFuncExport& primary = all_funcs[driven[0]];
  if (ds.natives && r.Chance(kTierDebugChance())) {
    std::vector<Statement*> debug_body = {
        mk::ExprStmt(t, mk::Native(t, "WasmEnterDebugging", {})),
        GuardedTry(ds.b,
                   {mk::ExprStmt(t, mk::Call(t, mk::Id(t, primary.var_name),
                                             ds.MakeArgsForSig(primary.sig)))}),
    };
    std::vector<Statement*> leave_finalizer = {
        mk::ExprStmt(t, mk::Native(t, "WasmLeaveDebugging", {})),
    };
    std::vector<Statement*> cycle = {
        mk::Try(t, std::move(debug_body), ds.b.FreshName("e"), {},
                &leave_finalizer),
    };
    if (primary.is_defined) {
      cycle.push_back(mk::ExprStmt(
          t,
          mk::Native(t, "WasmTierUpFunction", {mk::Id(t, primary.var_name)})));
    }
    cycle.push_back(GuardedTry(
        ds.b,
        {mk::ExprStmt(t, mk::Call(t, mk::Id(t, primary.var_name),
                                  ds.MakeArgsForSig(primary.sig,
                                                    /*prefer_alt=*/true)))}));
    out->push_back(IfFunctionGuard(t, primary.var_name, std::move(cycle)));
  }

  if (ds.natives && r.Chance(kTierCodeGcChance())) {
    out->push_back(GuardedTry(
        ds.b, {mk::ExprStmt(t, mk::Native(t, "FlushLiftoffCode", {})),
               mk::ExprStmt(t, mk::Native(t, "WasmTriggerCodeGC", {}))}));
  }
  if (r.Chance(GcChance())) {
    out->push_back(MaybeGcStmt(ds.b));
  }

  *detail =
      StringPrintf("WasmJsDrive tier-drive (%zu export(s))", driven.size());
  return true;
}

}  // namespace wasm_js_drive
}  // namespace redline
