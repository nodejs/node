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
using wasm_js_drive::BuildInspectWasmExceptionStmt;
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
using wasm_js_drive::PickPreferredCallable;

// Exceptions and stacks tunables.
REDLINE_TUNABLE(kStackProbeMargin, "mutators.WasmJsDrive.stack_probe_margin", 8,
                1, 64,
                "remaining frames reserved before JS-to-Wasm stack overflow");
REDLINE_TUNABLE(kStackOverflowChance,
                "mutators.WasmJsDrive.stack_overflow_chance", 0.75, 0.0, 1.0,
                "probability of testing stack overflow in both directions");
REDLINE_TUNABLE(
    kPrepareStackChance, "mutators.WasmJsDrive.prepare_stack_chance", 0.85, 0.0,
    1.0, "probability of inspecting CallSite frames via prepareStackTrace");
REDLINE_TUNABLE(kReentrantLoopCalls,
                "mutators.WasmJsDrive.reentrant_loop_calls", 2, 1, 8,
                "calls per export during re-entrant exception checks");

// Debugger and profiler tunables.
REDLINE_TUNABLE(kProfilerSamples, "mutators.WasmJsDrive.profiler_samples", 3, 1,
                16, "profile triggerSample calls during Wasm execution");
REDLINE_TUNABLE(kReplEvalChance, "mutators.WasmJsDrive.repl_eval_chance", 0.65,
                0.0, 1.0, "probability of calling %RuntimeEvaluateREPL");

bool HasRuntimeFuncImports(const wasm::ModuleAnalysis& analysis,
                           const CompileOptionsInfo& compile_opts) {
  return std::ranges::any_of(
      analysis.imports, [&](const wasm::ImportInfo& imp) {
        return imp.kind == wasm::ImportExportKind::kFunction &&
               !compile_opts.IsCompileTimeImport(imp, analysis);
      });
}

}  // namespace

namespace wasm_js_drive {

// Mode 9: Exceptions across Wasm/JS frames, Error.stack and prepareStackTrace,
// bounded re-entrancy and stack overflow in both directions.
bool EmitExceptionsAndStacksMode(DriveState& ds, const TargetBinding& binding,
                                 const CompileOptionsInfo& compile_opts,
                                 std::vector<Statement*>* out,
                                 std::string* detail) {
  Tree* t = ds.tree();
  Random& r = ds.rng();

  std::vector<BoundFuncExport> funcs_a = CollectExportedFunctions(ds.analysis);
  if (funcs_a.empty()) {
    return false;
  }

  const bool has_func_imp = HasRuntimeFuncImports(ds.analysis, compile_opts);
  std::string_view cb_mode_var = ds.b.FreshName("wcbm");
  std::string_view reenter_var = ds.b.FreshName("wre");
  std::string_view depth_var = ds.b.FreshName("wdep");
  std::string_view throw_fn_var = ds.b.FreshName("wth");
  std::string_view tag_var = ds.b.FreshName("wtg");

  out->push_back(mk::Let(t, cb_mode_var, mk::Num(t, 0)));
  out->push_back(mk::Let(t, reenter_var, mk::Null(t)));
  out->push_back(mk::Let(t, depth_var, mk::Num(t, 0)));
  out->push_back(mk::Let(t, throw_fn_var, mk::Null(t)));
  out->push_back(mk::Let(t, tag_var, mk::Null(t)));
  out->push_back(GuardedTry(
      ds.b,
      {mk::ExprStmt(
          t, mk::Assign(
                 t, mk::Id(t, tag_var),
                 mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Tag"),
                         {mk::Object(
                             t, {mk::Prop(
                                    t, "parameters",
                                    mk::Array(t, {mk::Str(t, "i32")}))})})))}));

  ImportBuildOptions imp_opts;
  if (has_func_imp) {
    imp_opts.reentrant = true;
    imp_opts.reenter_fn_var = reenter_var;
    imp_opts.depth_var = depth_var;
    imp_opts.cb_mode_var = cb_mode_var;
    imp_opts.enable_exception_stack_callbacks = true;
    imp_opts.wasm_throw_fn_var = throw_fn_var;
    imp_opts.wasm_tag_var = tag_var;
    imp_opts.wasm_tag_params = {wasm::ValueType::I32()};
  }
  BuiltImportObject built = BuildRuntimeImports(ds, compile_opts, imp_opts);
  for (Statement* s : built.setup_stmts) {
    out->push_back(s);
  }

  std::string_view mod_var = ds.b.FreshName("wmod");
  std::string_view exp_a = ds.b.FreshName("wexpA");
  std::string_view exp_b = ds.b.FreshName("wexpB");
  out->push_back(mk::Let(t, mod_var, mk::Null(t)));
  out->push_back(mk::Let(t, exp_a, MakeNullProtoObject(t)));
  out->push_back(mk::Let(t, exp_b, MakeNullProtoObject(t)));
  std::vector<Expression*> mod_args = {mk::Id(t, binding.bytes_var)};
  if (Expression* o = BuildCompileOptionsExpr(t, compile_opts, false)) {
    mod_args.push_back(o);
  }
  std::string_view ia_name = ds.b.FreshName("wia");
  std::string_view ib_name = ds.b.FreshName("wib");
  std::string_view tag_inst_var = ds.b.FreshName("wtgi");
  out->push_back(mk::Let(t, ib_name, mk::Null(t)));
  out->push_back(mk::Let(t, tag_inst_var, mk::Null(t)));
  out->push_back(GuardedTry(
      ds.b,
      {mk::ExprStmt(
           t, mk::Assign(
                  t, mk::Id(t, mod_var),
                  mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Module"),
                          std::move(mod_args)))),
       mk::Const(
           t, ia_name,
           mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"),
                   {mk::Id(t, mod_var), mk::Id(t, built.import_obj_var)})),
       mk::ExprStmt(
           t,
           mk::Assign(
               t, mk::Id(t, ib_name),
               mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"),
                       {mk::Id(t, mod_var), mk::Id(t, built.import_obj_var)}))),
       mk::ExprStmt(t,
                    mk::Assign(t, mk::Id(t, exp_a),
                               mk::Member(t, mk::Id(t, ia_name), "exports"))),
       mk::ExprStmt(
           t, mk::Assign(t, mk::Id(t, exp_b),
                         mk::Member(t, mk::Id(t, ib_name), "exports")))}));

  CaptureExportedRefGlobals(ds, exp_a, out);
  BindExportedFunctions(ds, exp_a, &funcs_a, out);

  std::vector<BoundFuncExport> funcs_b = CollectExportedFunctions(ds.analysis);
  for (BoundFuncExport& bf : funcs_b) {
    bf.var_name = ds.b.FreshName("wfb");
    out->push_back(
        mk::Const(t, bf.var_name, OwnPropAccess(t, exp_b, bf.export_name)));
  }

  // Prefer an exported tag on `instB` if available.
  for (const wasm::ExportInfo& exp : ds.analysis.exports) {
    if (exp.kind == wasm::ImportExportKind::kTag &&
        exp.index < ds.analysis.tags.size()) {
      const wasm::TagInfo& ti = ds.analysis.tags[exp.index];
      if (ti.params.size() == 1 &&
          ti.params[0].kind == wasm::ValueTypeKind::kI32) {
        std::string_view et_var = ds.b.FreshName("wetg");
        out->push_back(mk::Const(t, et_var, OwnPropAccess(t, exp_b, exp.name)));
        out->push_back(mk::If(
            t, mk::Id(t, et_var),
            mk::Block(t, {mk::ExprStmt(t, mk::Assign(t, mk::Id(t, tag_var),
                                                     mk::Id(t, et_var))),
                          mk::ExprStmt(t, mk::Assign(t, mk::Id(t, tag_inst_var),
                                                     mk::Id(t, ib_name)))})));
        break;
      }
    }
  }

  // Bind thunks for re-entrant calls and throwing Wasm exports.
  const BoundFuncExport* target_a =
      PickPreferredCallable(ds, funcs_a, /*prefer_import_reach=*/true,
                            /*prefer_throw_reach=*/false);
  if (target_a == nullptr) {
    return false;
  }
  const BoundFuncExport* re_b =
      PickPreferredCallable(ds, funcs_b, /*prefer_import_reach=*/true,
                            /*prefer_throw_reach=*/false);
  const BoundFuncExport* th_b =
      PickPreferredCallable(ds, funcs_b, /*prefer_import_reach=*/false,
                            /*prefer_throw_reach=*/true);
  if (re_b != nullptr) {
    out->push_back(IfFunctionGuard(
        t, re_b->var_name,
        {mk::ExprStmt(
            t,
            mk::Assign(
                t, mk::Id(t, reenter_var),
                mk::Arrow(t, {},
                          {mk::Return(
                              t, mk::Call(t, mk::Id(t, re_b->var_name),
                                          ds.MakeArgsForSig(re_b->sig)))})))}));
  }
  if (th_b != nullptr) {
    out->push_back(IfFunctionGuard(
        t, th_b->var_name,
        {mk::ExprStmt(
            t,
            mk::Assign(
                t, mk::Id(t, throw_fn_var),
                mk::Arrow(t, {},
                          {mk::Return(
                              t, mk::Call(t, mk::Id(t, th_b->var_name),
                                          ds.MakeArgsForSig(th_b->sig)))})))}));
  }

  // 1. Bounded re-entrancy JS -> Wasm -> JS -> Wasm.
  const int loops = kReentrantLoopCalls.AsInt();
  for (int i = 0; i < loops; ++i) {
    out->push_back(
        MakeCallFnStmt(ds, target_a->var_name, target_a->sig, i > 0));
  }

  // 2. Inspect `Error.prepareStackTrace` with Wasm CallSites and
  // `Error.stack`.
  if (r.Chance(kPrepareStackChance())) {
    std::string_view err_p = ds.b.FreshName("we");
    std::string_view sites_p = ds.b.FreshName("ws");
    std::string_view site_var = ds.b.FreshName("wcs");
    std::vector<Statement*> pst_loop = {
        GuardedTry(
            ds.b,
            {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, site_var),
                                            "getFunctionName", {})),
             mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, site_var),
                                            "getScriptNameOrSourceURL", {})),
             mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, site_var),
                                            "getLineNumber", {})),
             mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, site_var),
                                            "getColumnNumber", {})),
             mk::ExprStmt(
                 t, mk::CallMethod(t, mk::Id(t, site_var), "getPosition", {})),
             mk::ExprStmt(
                 t, mk::CallMethod(t, mk::Id(t, site_var), "toString", {}))}),
    };
    Expression* pst_fn = mk::Arrow(
        t, {err_p, sites_p},
        {mk::ForOf(t, VariableKind::kConst, site_var, mk::Id(t, sites_p),
                   mk::Block(t, std::move(pst_loop))),
         mk::Return(t, mk::Member(t, mk::Id(t, sites_p), "length"))});
    std::string_view ce_var = ds.b.FreshName("wce");
    std::vector<Statement*> pst_try = {
        mk::ExprStmt(
            t, mk::Assign(
                   t, mk::Member(t, mk::Id(t, "Error"), "prepareStackTrace"),
                   pst_fn)),
        mk::ExprStmt(t, mk::Assign(t, mk::Id(t, cb_mode_var), mk::Num(t, 2))),
        mk::Try(t,
                {mk::ExprStmt(t, mk::Call(t, mk::Id(t, target_a->var_name),
                                          ds.MakeArgsForSig(target_a->sig)))},
                ce_var,
                {mk::ExprStmt(t, mk::Member(t, mk::Id(t, ce_var), "stack"))}),
        mk::ExprStmt(
            t, mk::Member(
                   t, mk::New(t, mk::Id(t, "Error"), {mk::Str(t, "wasm_top")}),
                   "stack")),
    };
    std::vector<Statement*> pst_fin = {
        mk::ExprStmt(
            t, mk::Assign(
                   t, mk::Member(t, mk::Id(t, "Error"), "prepareStackTrace"),
                   mk::Undefined(t))),
        mk::ExprStmt(t, mk::Assign(t, mk::Id(t, cb_mode_var), mk::Num(t, 0))),
    };
    out->push_back(IfFunctionGuard(
        t, target_a->var_name,
        {mk::Try(t, std::move(pst_try), ds.b.FreshName("e"), {}, &pst_fin)}));
  }

  // 3. JS exception thrown through Wasm frame and caught back in JS.
  if (has_func_imp) {
    std::string_view je_var = ds.b.FreshName("wje");
    auto make_reset_mode = [&]() -> std::vector<Statement*> {
      return {mk::ExprStmt(
          t, mk::Assign(t, mk::Id(t, cb_mode_var), mk::Num(t, 0)))};
    };
    std::vector<Statement*> reset3 = make_reset_mode();
    out->push_back(IfFunctionGuard(
        t, target_a->var_name,
        {mk::Try(
            t,
            {mk::ExprStmt(t,
                          mk::Assign(t, mk::Id(t, cb_mode_var), mk::Num(t, 1))),
             mk::ExprStmt(t, mk::Call(t, mk::Id(t, target_a->var_name),
                                      ds.MakeArgsForSig(target_a->sig)))},
            je_var,
            {GuardedTry(ds.b, {mk::ExprStmt(t, mk::Member(t, mk::Id(t, je_var),
                                                          "stack"))})},
            &reset3)}));

    // 4. Wasm exception unwinding through JS callback.
    std::string_view we_var = ds.b.FreshName("wwe");
    std::vector<Statement*> reset4 = make_reset_mode();
    out->push_back(IfFunctionGuard(
        t, target_a->var_name,
        {mk::Try(
            t,
            {mk::ExprStmt(t,
                          mk::Assign(t, mk::Id(t, cb_mode_var), mk::Num(t, 3))),
             mk::ExprStmt(t, mk::Call(t, mk::Id(t, target_a->var_name),
                                      ds.MakeArgsForSig(target_a->sig)))},
            we_var,
            {BuildInspectWasmExceptionStmt(ds, we_var, tag_var, tag_inst_var)},
            &reset4)}));
  }

  // 5. Stack overflow in both directions.
  if (r.Chance(kStackOverflowChance())) {
    if (has_func_imp) {
      std::vector<Statement*> reset_mode = {mk::ExprStmt(
          t, mk::Assign(t, mk::Id(t, cb_mode_var), mk::Num(t, 0)))};
      out->push_back(IfFunctionGuard(
          t, target_a->var_name,
          {mk::Try(
              t,
              {mk::ExprStmt(
                   t, mk::Assign(t, mk::Id(t, cb_mode_var), mk::Num(t, 4))),
               mk::ExprStmt(t, mk::Call(t, mk::Id(t, target_a->var_name),
                                        ds.MakeArgsForSig(target_a->sig)))},
              ds.b.FreshName("e"), {}, &reset_mode)}));
    }

    // Measure current stack headroom and recurse JS -> Wasm near stack limit.
    std::string_view d_var = ds.b.FreshName("wsd");
    std::string_view probe_fn = ds.b.FreshName("wspr");
    std::string_view start_var = ds.b.FreshName("wsst");
    std::string_view rec_fn = ds.b.FreshName("wsrec");
    std::string_view n_param = ds.b.FreshName("wn");
    std::string_view re_err = ds.b.FreshName("wre");
    const int margin = kStackProbeMargin.AsInt();

    std::vector<Statement*> overflow_seq = {
        mk::Let(t, d_var, mk::Num(t, 0)),
        mk::Const(
            t, probe_fn,
            mk::Arrow(t, {},
                      {mk::ExprStmt(t, mk::Update(t, fast::UpdateOp::kIncrement,
                                                  false, mk::Id(t, d_var))),
                       mk::Return(t, mk::Call(t, mk::Id(t, probe_fn), {}))})),
        GuardedTry(ds.b,
                   {mk::ExprStmt(t, mk::Call(t, mk::Id(t, probe_fn), {}))}),
        mk::Const(
            t, start_var,
            mk::Cond(t,
                     mk::Binary(t, BinaryOp::kGreaterThan, mk::Id(t, d_var),
                                mk::Num(t, static_cast<double>(margin))),
                     mk::Binary(t, BinaryOp::kSub, mk::Id(t, d_var),
                                mk::Num(t, static_cast<double>(margin))),
                     mk::Num(t, 0))),
        mk::Const(
            t, rec_fn,
            mk::Arrow(
                t, {n_param},
                {mk::If(
                     t,
                     mk::Binary(t, BinaryOp::kGreaterThanEq, mk::Id(t, n_param),
                                mk::Id(t, start_var)),
                     mk::Block(
                         t,
                         {mk::Try(
                             t,
                             {mk::ExprStmt(
                                 t,
                                 mk::Call(t, mk::Id(t, target_a->var_name),
                                          ds.MakeArgsForSig(target_a->sig)))},
                             re_err,
                             {mk::If(
                                 t,
                                 mk::Binary(t, BinaryOp::kInstanceof,
                                            mk::Id(t, re_err),
                                            mk::Id(t, "RangeError")),
                                 mk::Block(t, {mk::Throw(
                                                  t, mk::Id(t, re_err))}))})})),
                 mk::Return(t, mk::Call(t, mk::Id(t, rec_fn),
                                        {mk::Binary(t, BinaryOp::kAdd,
                                                    mk::Id(t, n_param),
                                                    mk::Num(t, 1))}))})),
        GuardedTry(ds.b, {mk::ExprStmt(t, mk::Call(t, mk::Id(t, rec_fn),
                                                   {mk::Num(t, 0)}))}),
    };
    out->push_back(
        IfFunctionGuard(t, target_a->var_name, std::move(overflow_seq)));
  }

  *detail = StringPrintf("WasmJsDrive exceptions-stacks (imp=%d)",
                         has_func_imp ? 1 : 0);
  return true;
}

// Mode 10: d8 debugger, REPL evaluation and listener-guarded CPU profiler.
bool EmitDebuggerProfilerMode(DriveState& ds, const TargetBinding& binding,
                              const CompileOptionsInfo& compile_opts,
                              std::vector<Statement*>* out,
                              std::string* detail) {
  Tree* t = ds.tree();
  Random& r = ds.rng();

  std::string_view cb_mode_var = ds.b.FreshName("wdm");
  out->push_back(mk::Let(t, cb_mode_var, mk::Num(t, 0)));

  ImportBuildOptions imp_opts;
  imp_opts.cb_mode_var = cb_mode_var;
  imp_opts.enable_debugger_callback = true;
  imp_opts.trigger_profiler_sample = true;
  BuiltImportObject built = BuildRuntimeImports(ds, compile_opts, imp_opts);
  for (Statement* s : built.setup_stmts) {
    out->push_back(s);
  }

  std::string_view mod_var;
  std::string_view exp_var;
  EmitFreshInstance(ds, binding.bytes_var, compile_opts, false,
                    built.import_obj_var, &mod_var, &exp_var, out);
  std::vector<BoundFuncExport> funcs = CollectExportedFunctions(ds.analysis);
  BindExportedFunctions(ds, exp_var, &funcs, out);
  const BoundFuncExport* primary =
      PickPreferredCallable(ds, funcs, /*prefer_import_reach=*/true,
                            /*prefer_throw_reach=*/false);

  // Debugger block: enable d8.debugger, break inside callback and disable.
  std::vector<Statement*> dbg_work = {
      mk::ExprStmt(t,
                   mk::CallMethod(t, mk::Member(t, mk::Id(t, "d8"), "debugger"),
                                  "enable", {})),
      mk::ExprStmt(t, mk::Assign(t, mk::Id(t, cb_mode_var), mk::Num(t, 5))),
      t->New<fast::DebuggerStatement>(),
  };
  if (primary != nullptr) {
    dbg_work.push_back(MakeCallFnStmt(ds, primary->var_name, primary->sig));
    dbg_work.push_back(mk::If(
        t, BuildHasD8PropExpr(t, "test"),
        mk::Block(
            t, {GuardedTry(ds.b,
                           {mk::ExprStmt(
                               t, mk::CallMethod(
                                      t, mk::Member(t, mk::Id(t, "d8"), "test"),
                                      "verifySourcePositions",
                                      {mk::Id(t, primary->var_name)}))})})));
  }
  std::vector<Statement*> dbg_fin = {
      mk::ExprStmt(t, mk::Assign(t, mk::Id(t, cb_mode_var), mk::Num(t, 0))),
      GuardedTry(ds.b, {mk::ExprStmt(
                           t, mk::CallMethod(
                                  t, mk::Member(t, mk::Id(t, "d8"), "debugger"),
                                  "disable", {}))}),
  };
  out->push_back(
      mk::If(t, BuildHasD8PropExpr(t, "debugger"),
             mk::Block(t, {mk::Try(t, std::move(dbg_work), ds.b.FreshName("e"),
                                   {}, &dbg_fin)})));

  // Bind `prof_ready` to `setOnProfileEndListener` in one statement so a
  // dropped setup line cannot leave `console.profileEnd` writing `v8.prof`.
  std::string_view prof_ready = ds.b.FreshName("wprof");
  std::string_view p_param = ds.b.FreshName("wp");
  const int samples = kProfilerSamples.AsInt();
  std::vector<Statement*> prof_work = {
      mk::ExprStmt(
          t, mk::Seq(
                 t, {mk::CallMethod(
                         t, mk::Member(t, mk::Id(t, "d8"), "profiler"),
                         "setOnProfileEndListener",
                         {mk::ArrowExpr(
                             t, {p_param},
                             mk::Member(t, mk::Id(t, p_param), "length"))}),
                     mk::Assign(t, mk::Id(t, prof_ready), mk::Bool(t, true))})),
      mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, "console"), "profile",
                                     {mk::Str(t, "wasm")})),
      mk::ExprStmt(t, mk::Assign(t, mk::Id(t, cb_mode_var), mk::Num(t, 5))),
  };
  for (int i = 0; i < samples; ++i) {
    if (primary != nullptr) {
      prof_work.push_back(
          MakeCallFnStmt(ds, primary->var_name, primary->sig, i > 0));
    }
    prof_work.push_back(mk::ExprStmt(
        t, mk::CallMethod(t, mk::Member(t, mk::Id(t, "d8"), "profiler"),
                          "triggerSample", {})));
  }
  std::vector<Statement*> prof_fin = {
      mk::ExprStmt(t, mk::Assign(t, mk::Id(t, cb_mode_var), mk::Num(t, 0))),
      mk::If(t, mk::Id(t, prof_ready),
             mk::Block(
                 t, {GuardedTry(
                        ds.b, {mk::ExprStmt(
                                  t, mk::CallMethod(t, mk::Id(t, "console"),
                                                    "profileEnd",
                                                    {mk::Str(t, "wasm")}))})})),
  };
  Expression* can_prof = mk::Logical(
      t, fast::LogicalOp::kAnd, BuildHasD8PropExpr(t, "profiler"),
      mk::Logical(
          t, fast::LogicalOp::kAnd,
          mk::Binary(t, BinaryOp::kStrictEq,
                     mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, "console")),
                     mk::Str(t, "object")),
          mk::Binary(t, BinaryOp::kStrictEq,
                     mk::Unary(t, UnaryOp::kTypeof,
                               mk::Member(t, mk::Id(t, "console"), "profile")),
                     mk::Str(t, "function"))));
  out->push_back(
      mk::If(t, can_prof,
             mk::Block(t, {mk::Let(t, prof_ready, mk::Bool(t, false)),
                           mk::Try(t, std::move(prof_work), ds.b.FreshName("e"),
                                   {}, &prof_fin)})));

  // Optional %RuntimeEvaluateREPL call inside the current context.
  if (ds.natives && r.Chance(kReplEvalChance())) {
    Expression* repl_call = mk::Native(t, "RuntimeEvaluateREPL",
                                       {mk::Str(t, "typeof WebAssembly")});
    out->push_back(GuardedTry(
        ds.b,
        {mk::ExprStmt(t, mk::CallMethod(t,
                                        mk::CallMethod(t, mk::Id(t, "Promise"),
                                                       "resolve", {repl_call}),
                                        "catch", {mk::Arrow(t, {}, {})}))}));
  }

  *detail = "WasmJsDrive debugger-profiler";
  return true;
}

}  // namespace wasm_js_drive
}  // namespace redline
