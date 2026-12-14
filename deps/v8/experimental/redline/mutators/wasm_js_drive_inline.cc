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
#include "experimental/redline/wasm/inline_edit.h"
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
using wasm_js_drive::PickPreferredCallable;

// JS-Wasm inlining mode tunables.
REDLINE_TUNABLE(kJsInlineAppendChance,
                "mutators.WasmJsDrive.js_inline_append_chance", 0.85, 0.0, 1.0,
                "probability of appending inlineable exports before driving");
REDLINE_TUNABLE(
    kJsInlineAppendMaxFuncs, "mutators.WasmJsDrive.max_js_inline_append_funcs",
    64, 8, 1024,
    "maximum defined functions allowed when appending inline suite");
REDLINE_TUNABLE(kJsInlineMaxBodyBytes,
                "mutators.WasmJsDrive.max_js_inline_body_bytes", 30, 8, 128,
                "maximum Wasm body bytes for TurboFan inline candidates");
REDLINE_TUNABLE(kJsInlineBoundaryNearExtraBytes,
                "mutators.WasmJsDrive.js_inline_boundary_near_extra_bytes", 8,
                1, 64, "extra bytes past inline limit for boundary bodies");
REDLINE_TUNABLE(kJsInlineBoundaryLargeBytes,
                "mutators.WasmJsDrive.js_inline_boundary_large_bytes", 520, 64,
                2048, "target byte size for large inline boundary bodies");
REDLINE_TUNABLE(kJsInlineWkiChance, "mutators.WasmJsDrive.js_inline_wki_chance",
                0.9, 0.0, 1.0,
                "probability of driving a well-known imports companion module");
REDLINE_TUNABLE(
    kJsInlineWkiMatchChance, "mutators.WasmJsDrive.js_inline_wki_match_chance",
    0.75, 0.0, 1.0,
    "probability of binding matching module imports to JS builtins");
REDLINE_TUNABLE(kJsInlineWarmupCalls,
                "mutators.WasmJsDrive.js_inline_warmup_calls", 4, 1, 32,
                "warmup calls before optimizing JS-Wasm inline callers");
REDLINE_TUNABLE(kJsInlineOsrIters, "mutators.WasmJsDrive.js_inline_osr_iters",
                24, 4, 256,
                "loop iterations inside the js-inline OSR caller function");
REDLINE_TUNABLE(kJsInlineOsrAt, "mutators.WasmJsDrive.js_inline_osr_at", 12, 1,
                128, "iteration index where the js-inline OSR caller triggers");
REDLINE_TUNABLE(kJsInlineMultiInstChance,
                "mutators.WasmJsDrive.js_inline_multi_inst_chance", 0.85, 0.0,
                1.0,
                "probability of building a second instance in js-inline mode");
REDLINE_TUNABLE(kJsInlineDeoptChance,
                "mutators.WasmJsDrive.js_inline_deopt_chance", 0.9, 0.0, 1.0,
                "probability of calling with deopt inputs after optimization");
REDLINE_TUNABLE(
    kJsInlineMismatchArityChance,
    "mutators.WasmJsDrive.js_inline_mismatch_arity_chance", 0.85, 0.0, 1.0,
    "probability of emitting mismatched-arity callers in js-inline");
REDLINE_TUNABLE(
    kJsInlinePolyChance, "mutators.WasmJsDrive.js_inline_poly_chance", 0.85,
    0.0, 1.0, "probability of emitting a polymorphic target transition caller");
REDLINE_TUNABLE(kJsInlineTryCallerChance,
                "mutators.WasmJsDrive.js_inline_try_caller_chance", 0.5, 0.0,
                1.0, "probability of emitting an inside-try contrast caller");
REDLINE_TUNABLE(kJsInlineBoundaryMaxExports,
                "mutators.WasmJsDrive.max_js_inline_boundary_exports", 3, 1, 8,
                "maximum boundary exports exercised in js-inline mode");
REDLINE_TUNABLE(kJsInlineMaxExistingExports,
                "mutators.WasmJsDrive.max_js_inline_existing_exports", 2, 0, 8,
                "maximum extra existing exports driven in js-inline mode");
REDLINE_TUNABLE(kJsInlineWkiWarmupCalls,
                "mutators.WasmJsDrive.js_inline_wki_warmup_calls", 4, 1, 16,
                "warmup calls before optimizing the WKI companion driver");
REDLINE_TUNABLE(kJsInlineDeoptProbes,
                "mutators.WasmJsDrive.js_inline_deopt_probes", 3, 1, 3,
                "number of deopt value variants called after optimization");
REDLINE_TUNABLE(kJsInlineMinSuiteRoom,
                "mutators.WasmJsDrive.js_inline_min_suite_room", 2, 2, 16,
                "minimum function and export slots needed for an inline suite");
REDLINE_TUNABLE(kJsInlineArrayProducerMinRoom,
                "mutators.WasmJsDrive.js_inline_array_producer_min_room", 5, 2,
                16, "minimum slot budget before adding an array GC producer");
REDLINE_TUNABLE(kJsInlineExtWkiChance,
                "mutators.WasmJsDrive.js_inline_ext_wki_chance", 0.0, 0.0, 1.0,
                "probability to drive an extended WKI and array companion");
REDLINE_TUNABLE(kJsInlineProtoChance,
                "mutators.WasmJsDrive.js_inline_proto_chance", 0.0, 0.0, 1.0,
                "probability to drive a js-prototypes companion");

struct InlineArgContext {
  std::string_view struct_gc_var;
  std::string_view array_gc_var;
  std::string array_export;
};

Expression* MakeInlineArg(DriveState& ds, const wasm::ValueType& vt,
                          const InlineArgContext& arg_ctx,
                          std::string_view export_name, size_t param_index,
                          int step_idx) {
  Tree* t = ds.tree();
  using K = wasm::ValueTypeKind;
  if (vt.kind == K::kI32) {
    return mk::Num(t, static_cast<double>((step_idx % 4) + 1));
  }
  if (vt.kind == K::kI64) {
    return MakeI64(t, static_cast<int64_t>((step_idx % 4) + 1));
  }
  if (vt.kind == K::kF32 || vt.kind == K::kF64) {
    return mk::Num(t, static_cast<double>(step_idx) + 1.5);
  }
  if (param_index == 0) {
    if (!arg_ctx.array_export.empty() && export_name == arg_ctx.array_export &&
        !arg_ctx.array_gc_var.empty()) {
      return mk::Id(t, arg_ctx.array_gc_var);
    }
    if (!arg_ctx.struct_gc_var.empty() &&
        (vt.kind == K::kExternRef || vt.kind == K::kIndexedRef ||
         vt.kind == K::kStructRef || vt.kind == K::kAnyRef ||
         vt.kind == K::kEqRef)) {
      return mk::Id(t, arg_ctx.struct_gc_var);
    }
  }
  return ds.MakeTypedArg(vt);
}

Expression* MakeDeoptValueForParam(DriveState& ds, const wasm::ValueType& vt,
                                   size_t variant) {
  Tree* t = ds.tree();
  using K = wasm::ValueTypeKind;
  switch (vt.kind) {
    case K::kI32:
      if (variant == 0) {
        return mk::Num(t, 1.5);
      }
      if (variant == 1) {
        return mk::Str(t, "bad");
      }
      return mk::Object(
          t, {mk::Method(
                 t, "valueOf",
                 mk::Function(t, "", {}, {mk::Return(t, mk::Num(t, 5))}))});
    case K::kI64:
      return variant == 0 ? static_cast<Expression*>(mk::Num(t, 42))
                          : static_cast<Expression*>(mk::Null(t));
    case K::kF32:
    case K::kF64:
      return variant == 0 ? static_cast<Expression*>(mk::Str(t, "nan"))
                          : static_cast<Expression*>(mk::Object(t, {}));
    case K::kExternRef:
      if (variant == 0) {
        return mk::Null(t);
      }
      if (variant == 1) {
        return mk::Object(t, {mk::Prop(t, "x", mk::Num(t, 1))});
      }
      return mk::Num(t, 123);
    default:
      return ds.MakeTypedArg(vt);
  }
}

void EmitInlineCallerForExport(DriveState& ds, const BoundFuncExport& bf,
                               const InlineArgContext& arg_ctx,
                               int warmup_calls, bool emit_deopt_probes,
                               std::vector<Statement*>* out) {
  Tree* t = ds.tree();
  std::string_view fn_js = ds.b.FreshName("wji");
  std::vector<std::string_view> pnames;
  std::vector<Expression*> pass_args;
  pnames.reserve(bf.sig.params.size());
  pass_args.reserve(bf.sig.params.size());
  for (size_t i = 0; i < bf.sig.params.size(); ++i) {
    std::string_view p = ds.b.FreshName("p");
    pnames.push_back(p);
    pass_args.push_back(mk::Id(t, p));
  }

  // Keep Wasm call outside any inner `try/catch` so TurboFan and Turbolev
  // can inline both wrapper and body.
  Expression* call_wasm =
      mk::Call(t, mk::Id(t, bf.var_name), std::move(pass_args));
  Expression* wrapper_fn =
      mk::Function(t, "", std::move(pnames), {mk::Return(t, call_wasm)});

  std::vector<Statement*> block;
  block.push_back(mk::Const(t, fn_js, wrapper_fn));

  const bool captures_gc =
      bf.sig.results.size() == 1 && bf.sig.results[0].IsRef() &&
      IsJsCompatibleValueType(bf.sig.results[0], ds.analysis);
  std::string_view gc_res;
  if (captures_gc) {
    gc_res = ds.b.FreshName("wgcout");
    out->push_back(mk::Let(t, gc_res, mk::Null(t)));
    ds.gc_refs.push_back(CapturedRef{gc_res, bf.sig.results[0]});
  }

  if (ds.natives) {
    block.push_back(mk::ExprStmt(
        t,
        mk::Native(t, "PrepareFunctionForOptimization", {mk::Id(t, fn_js)})));
  }

  auto make_args = [&](int step) {
    std::vector<Expression*> args;
    args.reserve(bf.sig.params.size());
    for (size_t i = 0; i < bf.sig.params.size(); ++i) {
      args.push_back(MakeInlineArg(ds, bf.sig.params[i], arg_ctx,
                                   bf.export_name, i, step));
    }
    return args;
  };

  auto emit_guarded_call = [&](int step) {
    Expression* c = mk::Call(t, mk::Id(t, fn_js), make_args(step));
    Statement* st = !gc_res.empty()
                        ? mk::ExprStmt(t, mk::Assign(t, mk::Id(t, gc_res), c))
                        : mk::ExprStmt(t, c);
    block.push_back(GuardedTry(ds.b, {st}));
  };

  for (int w = 0; w < warmup_calls; ++w) {
    emit_guarded_call(w);
  }
  if (ds.natives) {
    block.push_back(mk::ExprStmt(
        t, mk::Native(t, "OptimizeMaglevOnNextCall", {mk::Id(t, fn_js)})));
    emit_guarded_call(warmup_calls);
    block.push_back(mk::ExprStmt(
        t, mk::Native(t, "OptimizeFunctionOnNextCall", {mk::Id(t, fn_js)})));
    emit_guarded_call(warmup_calls + 1);
  }

  if (emit_deopt_probes && !bf.sig.params.empty()) {
    const size_t probes = static_cast<size_t>(kJsInlineDeoptProbes.AsInt());
    for (size_t v = 0; v < probes; ++v) {
      std::vector<Expression*> dargs = make_args(0);
      const size_t target_p = v % bf.sig.params.size();
      dargs[target_p] = MakeDeoptValueForParam(ds, bf.sig.params[target_p], v);
      block.push_back(GuardedTry(
          ds.b,
          {mk::ExprStmt(t, mk::Call(t, mk::Id(t, fn_js), std::move(dargs)))}));
    }
  }

  out->push_back(IfFunctionGuard(t, bf.var_name, std::move(block)));
}

Expression* MakeWkiModuleOptions(Tree* t) {
  return mk::Object(
      t, {mk::Prop(t, "builtins", mk::Array(t, {mk::Str(t, "js-string")})),
          mk::Prop(t, "importedStringConstants", mk::Str(t, "c"))});
}

void EmitWkiCompanionDriver(DriveState& ds, std::vector<Statement*>* out) {
  Tree* t = ds.tree();
  std::string_view wki_bytes_var = ds.b.FreshName("wwkib");
  std::string_view wki_exp_var = ds.b.FreshName("wwkie");
  std::string_view dv_var = ds.b.FreshName("wwkdv");
  std::string_view fc_var = ds.b.FreshName("wwkfc");
  std::string_view fast_fn_var = ds.b.FreshName("wwkff");
  std::string_view imp_var = ds.b.FreshName("wwkiimp");

  out->push_back(mk::Const(
      t, wki_bytes_var,
      mk::New(t, mk::Id(t, "Uint8Array"),
              {mk::WasmBytes(t, wasm::BuildWellKnownImportsModule())})));
  out->push_back(mk::Const(
      t, dv_var,
      mk::New(t, mk::Id(t, "DataView"),
              {mk::New(t, mk::Id(t, "ArrayBuffer"), {mk::Num(t, 16)})})));

  // Instantiate `d8.test.FastCAPI` cleanly when `--expose-fast-api` is active.
  Expression* has_fc = mk::Logical(
      t, fast::LogicalOp::kAnd,
      mk::Binary(t, BinaryOp::kStrictEq,
                 mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, "d8")),
                 mk::Str(t, "object")),
      mk::Logical(
          t, fast::LogicalOp::kAnd, mk::Id(t, "d8"),
          mk::Logical(t, fast::LogicalOp::kAnd,
                      mk::Member(t, mk::Id(t, "d8"), "test"),
                      mk::Member(t, mk::Member(t, mk::Id(t, "d8"), "test"),
                                 "FastCAPI"))));
  out->push_back(mk::Const(
      t, fc_var,
      mk::Cond(t, has_fc,
               mk::New(t,
                       mk::Member(t, mk::Member(t, mk::Id(t, "d8"), "test"),
                                  "FastCAPI"),
                       {}),
               mk::Object(t, {}))));
  Expression* has_add_no_opt = mk::Binary(
      t, BinaryOp::kStrictEq,
      mk::Unary(t, UnaryOp::kTypeof,
                mk::Member(t, mk::Id(t, fc_var), "add_all_no_options")),
      mk::Str(t, "function"));
  out->push_back(mk::Const(
      t, fast_fn_var,
      mk::Cond(t, has_add_no_opt,
               BindPrototypeCall(
                   t, mk::Member(t, mk::Id(t, fc_var), "add_all_no_options")),
               mk::ArrowExpr(t, {}, mk::Num(t, 0)))));

  Expression* byte_len_desc =
      mk::CallMethod(t, mk::Id(t, "Object"), "getOwnPropertyDescriptor",
                     {mk::Member(t, mk::Id(t, "DataView"), "prototype"),
                      mk::Str(t, "byteLength")});
  auto make_math = [&]() { return mk::Id(t, "Math"); };
  auto make_num_str = [&]() {
    return mk::Member(t, mk::Member(t, mk::Id(t, "Number"), "prototype"),
                      "toString");
  };
  auto make_str_proto = [&]() {
    return mk::Member(t, mk::Id(t, "String"), "prototype");
  };
  auto make_dv_proto = [&]() {
    return mk::Member(t, mk::Id(t, "DataView"), "prototype");
  };

  std::vector<Node*> mprops = {
      mk::Prop(t, "sin", mk::Member(t, make_math(), "sin")),
      mk::Prop(t, "cos", mk::Member(t, make_math(), "cos")),
      mk::Prop(t, "sqrt", mk::Member(t, make_math(), "sqrt")),
      mk::Prop(t, "log", mk::Member(t, make_math(), "log")),
      mk::Prop(t, "pow", mk::Member(t, make_math(), "pow")),
      mk::Prop(t, "atan2", mk::Member(t, make_math(), "atan2")),
      mk::Prop(t, "i2s", BindPrototypeCall(t, make_num_str())),
      mk::Prop(t, "d2s", BindPrototypeCall(t, make_num_str())),
      mk::Prop(
          t, "toLower",
          BindPrototypeCall(t, mk::Member(t, make_str_proto(), "toLowerCase"))),
      mk::Prop(
          t, "indexOf",
          BindPrototypeCall(t, mk::Member(t, make_str_proto(), "indexOf"))),
      mk::Prop(
          t, "dvGet32",
          BindPrototypeCall(t, mk::Member(t, make_dv_proto(), "getInt32"))),
      mk::Prop(
          t, "dvSet32",
          BindPrototypeCall(t, mk::Member(t, make_dv_proto(), "setInt32"))),
      mk::Prop(
          t, "dvGet64",
          BindPrototypeCall(t, mk::Member(t, make_dv_proto(), "getFloat64"))),
      mk::Prop(t, "dvLen",
               BindPrototypeCall(t, mk::Member(t, byte_len_desc, "get"))),
      mk::Prop(t, "fastApi", mk::Id(t, fast_fn_var)),
  };
  out->push_back(mk::Const(
      t, imp_var,
      mk::Object(t, {mk::Prop(t, "m", mk::Object(t, std::move(mprops)))})));
  out->push_back(mk::Let(t, wki_exp_var, MakeNullProtoObject(t)));

  std::string_view mvar = ds.b.FreshName("wwkim");
  std::string_view ivar = ds.b.FreshName("wwkii");
  out->push_back(GuardedTry(
      ds.b,
      {mk::Const(t, mvar,
                 mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Module"),
                         {mk::Id(t, wki_bytes_var), MakeWkiModuleOptions(t)})),
       mk::Const(t, ivar,
                 mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"),
                         {mk::Id(t, mvar), mk::Id(t, imp_var)})),
       mk::ExprStmt(t,
                    mk::Assign(t, mk::Id(t, wki_exp_var),
                               mk::Member(t, mk::Id(t, ivar), "exports")))}));

  std::string_view fn_math = ds.b.FreshName("wkm");
  std::string_view fn_str = ds.b.FreshName("wks");
  std::string_view fn_dv = ds.b.FreshName("wkd");
  std::string_view fn_fast = ds.b.FreshName("wkf");
  out->push_back(
      mk::Const(t, fn_math, OwnPropAccess(t, wki_exp_var, "run_math")));
  out->push_back(
      mk::Const(t, fn_str, OwnPropAccess(t, wki_exp_var, "run_str")));
  out->push_back(mk::Const(t, fn_dv, OwnPropAccess(t, wki_exp_var, "run_dv")));
  out->push_back(
      mk::Const(t, fn_fast, OwnPropAccess(t, wki_exp_var, "run_fast")));

  std::string_view drv_fn = ds.b.FreshName("wwkidrv");
  std::string_view k_var = ds.b.FreshName("k");
  std::vector<Statement*> drv_body = {
      mk::ExprStmt(t, mk::Call(t, mk::Id(t, fn_math),
                               {mk::Num(t, 1.25), mk::Id(t, k_var)})),
      mk::ExprStmt(t, mk::Call(t, mk::Id(t, fn_str),
                               {mk::Str(t, "HeLLo World"), mk::Str(t, "world"),
                                mk::Num(t, 0)})),
      mk::ExprStmt(t, mk::Call(t, mk::Id(t, fn_dv),
                               {mk::Id(t, dv_var), mk::Id(t, k_var)})),
      mk::Return(t, mk::Call(t, mk::Id(t, fn_fast),
                             {mk::Id(t, fc_var), mk::Id(t, k_var)})),
  };

  std::vector<Statement*> run_stmts;
  run_stmts.push_back(
      mk::Const(t, drv_fn, mk::Function(t, "", {k_var}, std::move(drv_body))));
  if (ds.natives) {
    run_stmts.push_back(mk::ExprStmt(
        t,
        mk::Native(t, "PrepareFunctionForOptimization", {mk::Id(t, drv_fn)})));
  }
  const int warm = kJsInlineWkiWarmupCalls.AsInt();
  for (int w = 0; w < warm; ++w) {
    run_stmts.push_back(GuardedTry(
        ds.b,
        {mk::ExprStmt(t, mk::Call(t, mk::Id(t, drv_fn),
                                  {mk::Num(t, static_cast<double>(w + 1))}))}));
  }
  if (ds.natives) {
    run_stmts.push_back(mk::ExprStmt(
        t, mk::Native(t, "WasmTierUpFunction", {mk::Id(t, fn_math)})));
    run_stmts.push_back(mk::ExprStmt(
        t, mk::Native(t, "WasmTierUpFunction", {mk::Id(t, fn_str)})));
    run_stmts.push_back(mk::ExprStmt(
        t, mk::Native(t, "WasmTierUpFunction", {mk::Id(t, fn_dv)})));
    run_stmts.push_back(mk::ExprStmt(
        t, mk::Native(t, "WasmTierUpFunction", {mk::Id(t, fn_fast)})));
    run_stmts.push_back(mk::ExprStmt(
        t, mk::Native(t, "OptimizeFunctionOnNextCall", {mk::Id(t, drv_fn)})));
  }
  run_stmts.push_back(GuardedTry(
      ds.b, {mk::ExprStmt(t, mk::Call(t, mk::Id(t, drv_fn), {mk::Num(t, 7)})),
             mk::ExprStmt(t, mk::Call(t, mk::Id(t, fn_fast),
                                      {mk::Object(t, {}), mk::Num(t, 3)}))}));
  out->push_back(IfFunctionGuard(t, fn_math, std::move(run_stmts)));

  // Optional `stringref` companion guarded in `try` for
  // `--experimental-wasm-stringref`.
  std::string_view sr_bytes_var = ds.b.FreshName("wsrb");
  std::string_view sr_exp_var = ds.b.FreshName("wsre");
  std::string_view sr_mod = ds.b.FreshName("wsrm");
  std::string_view sr_inst = ds.b.FreshName("wsri");
  out->push_back(
      mk::Const(t, sr_bytes_var,
                mk::New(t, mk::Id(t, "Uint8Array"),
                        {mk::WasmBytes(t, wasm::BuildStringRefWkiModule())})));
  out->push_back(mk::Let(t, sr_exp_var, MakeNullProtoObject(t)));
  Expression* sr_imp = mk::Object(
      t, {mk::Prop(
             t, "m",
             mk::Object(t, {mk::Prop(t, "parseFloat", mk::Id(t, "parseFloat")),
                            mk::Prop(t, "toLower",
                                     BindPrototypeCall(
                                         t, mk::Member(t, make_str_proto(),
                                                       "toLowerCase")))}))});
  out->push_back(GuardedTry(
      ds.b,
      {mk::Const(t, sr_mod,
                 mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Module"),
                         {mk::Id(t, sr_bytes_var)})),
       mk::Const(t, sr_inst,
                 mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"),
                         {mk::Id(t, sr_mod), sr_imp})),
       mk::ExprStmt(
           t, mk::Assign(t, mk::Id(t, sr_exp_var),
                         mk::Member(t, mk::Id(t, sr_inst), "exports")))}));
  std::string_view fn_sr = ds.b.FreshName("wsrf");
  out->push_back(mk::Const(t, fn_sr, OwnPropAccess(t, sr_exp_var, "run_sr")));
  std::vector<Statement*> sr_calls;
  sr_calls.push_back(GuardedTry(
      ds.b,
      {mk::ExprStmt(t, mk::Call(t, mk::Id(t, fn_sr), {mk::Str(t, "3.5")}))}));
  if (ds.natives) {
    sr_calls.push_back(mk::ExprStmt(
        t, mk::Native(t, "WasmTierUpFunction", {mk::Id(t, fn_sr)})));
  }
  sr_calls.push_back(GuardedTry(
      ds.b,
      {mk::ExprStmt(t, mk::Call(t, mk::Id(t, fn_sr), {mk::Str(t, "12.25")}))}));
  out->push_back(IfFunctionGuard(t, fn_sr, std::move(sr_calls)));
}

std::string_view EmitCompanionInstantiate(DriveState& ds,
                                          const std::vector<uint8_t>& bytes,
                                          Expression* imports,
                                          Expression* compile_opts,
                                          std::vector<Statement*>* out) {
  Tree* t = ds.tree();
  std::string_view b_var = ds.b.FreshName("wcb");
  std::string_view e_var = ds.b.FreshName("wce");
  std::string_view m_var = ds.b.FreshName("wcm");
  std::string_view i_var = ds.b.FreshName("wci");
  out->push_back(mk::Const(
      t, b_var,
      mk::New(t, mk::Id(t, "Uint8Array"), {mk::WasmBytes(t, bytes)})));
  out->push_back(mk::Let(t, e_var, MakeNullProtoObject(t)));
  out->push_back(GuardedTry(
      ds.b,
      {mk::Const(t, m_var,
                 mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Module"),
                         {mk::Id(t, b_var), compile_opts})),
       mk::Const(t, i_var,
                 mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"),
                         {mk::Id(t, m_var), imports})),
       mk::ExprStmt(t,
                    mk::Assign(t, mk::Id(t, e_var),
                               mk::Member(t, mk::Id(t, i_var), "exports")))}));
  return e_var;
}

void EmitExtWkiCompanionDriver(DriveState& ds, std::vector<Statement*>* out) {
  Tree* t = ds.tree();
  std::string_view dv = ds.b.FreshName("wedv");
  out->push_back(mk::Const(
      t, dv,
      mk::New(t, mk::Id(t, "DataView"),
              {mk::New(t, mk::Id(t, "ArrayBuffer"), {mk::Num(t, 16)})})));

  auto make_math = [&]() { return mk::Id(t, "Math"); };
  auto make_dv_proto = [&]() {
    return mk::Member(t, mk::Id(t, "DataView"), "prototype");
  };
  std::vector<Node*> mprops = {
      mk::Prop(t, "acos", mk::Member(t, make_math(), "acos")),
      mk::Prop(t, "asin", mk::Member(t, make_math(), "asin")),
      mk::Prop(t, "atan", mk::Member(t, make_math(), "atan")),
      mk::Prop(t, "tan", mk::Member(t, make_math(), "tan")),
      mk::Prop(t, "exp", mk::Member(t, make_math(), "exp")),
      mk::Prop(
          t, "dvGetUint16",
          BindPrototypeCall(t, mk::Member(t, make_dv_proto(), "getUint16"))),
      mk::Prop(
          t, "dvSetUint8",
          BindPrototypeCall(t, mk::Member(t, make_dv_proto(), "setUint8"))),
      mk::Prop(
          t, "dvGetFloat32",
          BindPrototypeCall(t, mk::Member(t, make_dv_proto(), "getFloat32"))),
      mk::Prop(
          t, "dvSetFloat32",
          BindPrototypeCall(t, mk::Member(t, make_dv_proto(), "setFloat32"))),
      mk::Prop(
          t, "dvSetFloat64",
          BindPrototypeCall(t, mk::Member(t, make_dv_proto(), "setFloat64"))),
      mk::Prop(
          t, "dvGetBigInt64",
          BindPrototypeCall(t, mk::Member(t, make_dv_proto(), "getBigInt64"))),
      mk::Prop(
          t, "dvSetBigInt64",
          BindPrototypeCall(t, mk::Member(t, make_dv_proto(), "setBigInt64"))),
  };
  Expression* imp =
      mk::Object(t, {mk::Prop(t, "m", mk::Object(t, std::move(mprops)))});
  Expression* opts = mk::Object(
      t, {mk::Prop(t, "builtins", mk::Array(t, {mk::Str(t, "js-string")}))});
  std::string_view e_exp = EmitCompanionInstantiate(
      ds, wasm::BuildExtWellKnownImportsModule(), imp, opts, out);

  std::string_view fn_ext = ds.b.FreshName("wex");
  out->push_back(mk::Const(t, fn_ext, OwnPropAccess(t, e_exp, "run_ext_wki")));

  std::string_view drv = ds.b.FreshName("wexdrv");
  std::string_view x_arg = ds.b.FreshName("x");
  std::vector<Statement*> drv_stmts = {
      mk::Const(t, drv,
                mk::Function(
                    t, "", {x_arg},
                    {mk::Return(t, mk::Call(t, mk::Id(t, fn_ext),
                                            {mk::Id(t, dv), mk::Str(t, "abcd"),
                                             mk::Id(t, x_arg)}))})),
  };
  if (ds.natives) {
    drv_stmts.push_back(mk::ExprStmt(
        t, mk::Native(t, "PrepareFunctionForOptimization", {mk::Id(t, drv)})));
  }
  const int warm = kJsInlineWkiWarmupCalls.AsInt();
  for (int w = 0; w < warm; ++w) {
    drv_stmts.push_back(GuardedTry(
        ds.b, {mk::ExprStmt(t, mk::Call(t, mk::Id(t, drv),
                                        {mk::Num(t, 0.1 * (w + 1))}))}));
  }
  if (ds.natives) {
    drv_stmts.push_back(mk::ExprStmt(
        t, mk::Native(t, "WasmTierUpFunction", {mk::Id(t, fn_ext)})));
    drv_stmts.push_back(mk::ExprStmt(
        t, mk::Native(t, "OptimizeFunctionOnNextCall", {mk::Id(t, drv)})));
  }
  drv_stmts.push_back(GuardedTry(
      ds.b,
      {mk::ExprStmt(t, mk::Call(t, mk::Id(t, drv), {mk::Num(t, 0.25)}))}));
  out->push_back(IfFunctionGuard(t, fn_ext, std::move(drv_stmts)));
}

void EmitJsPrototypesCompanionDriver(DriveState& ds,
                                     std::vector<Statement*>* out) {
  Tree* t = ds.tree();
  std::string_view p0 = ds.b.FreshName("wp0");
  std::string_view p1 = ds.b.FreshName("wp1");
  std::string_view cons = ds.b.FreshName("wpcons");
  out->push_back(mk::Const(t, p0, mk::Object(t, {})));
  out->push_back(mk::Const(t, p1, mk::Object(t, {})));
  out->push_back(mk::Const(t, cons, mk::Object(t, {})));

  Expression* imp = mk::Object(
      t, {mk::Prop(t, "p",
                   mk::Object(t, {mk::Prop(t, "p0", mk::Id(t, p0)),
                                  mk::Prop(t, "p1", mk::Id(t, p1))}))});
  Expression* opts = mk::Object(
      t,
      {mk::Prop(t, "builtins", mk::Array(t, {mk::Str(t, "js-prototypes")}))});
  std::string_view p_exp = EmitCompanionInstantiate(
      ds, wasm::BuildJsPrototypesModule(), imp, opts, out);

  std::string_view fn_setup = ds.b.FreshName("wps");
  out->push_back(mk::Const(t, fn_setup, OwnPropAccess(t, p_exp, "setup")));

  std::string_view inst_var = ds.b.FreshName("wpo");
  std::vector<Statement*> proto_steps = {
      mk::ExprStmt(t, mk::Call(t, mk::Id(t, fn_setup), {mk::Id(t, cons)})),
      mk::Const(t, inst_var,
                mk::New(t, mk::Member(t, mk::Id(t, cons), "P0"), {})),
      mk::ExprStmt(t, mk::CallMethod(t, mk::Member(t, mk::Id(t, cons), "P0"),
                                     "stat", {})),
      mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, inst_var), "m", {})),
      mk::ExprStmt(t, mk::Assign(t, mk::Member(t, mk::Id(t, inst_var), "acc"),
                                 mk::Id(t, inst_var))),
      mk::ExprStmt(t, mk::Member(t, mk::Id(t, inst_var), "acc")),
      mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, p1), "sub", {})),
      mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, p1), "x", {})),
  };
  out->push_back(
      IfFunctionGuard(t, fn_setup, {GuardedTry(ds.b, std::move(proto_steps))}));
}

void EmitPolymorphicAndMultiCallers(DriveState& ds, const BoundFuncExport& bfA,
                                    const BoundFuncExport* bfB,
                                    const InlineArgContext& arg_ctx,
                                    int warmup_calls,
                                    std::vector<Statement*>* out) {
  Tree* t = ds.tree();
  Random& r = ds.rng();

  // Polymorphic target transition (`WrongCallTarget` / `WrongFeedbackCell`).
  if (r.Chance(kJsInlinePolyChance())) {
    std::string_view poly_fn = ds.b.FreshName("wjpoly");
    std::string_view callee_p = ds.b.FreshName("callee");
    std::string_view fb_fn = ds.b.FreshName("wjfb");
    std::vector<std::string_view> pnames = {callee_p};
    std::vector<Expression*> pass_args;
    for (size_t i = 0; i < bfA.sig.params.size(); ++i) {
      std::string_view p = ds.b.FreshName("p");
      pnames.push_back(p);
      pass_args.push_back(mk::Id(t, p));
    }
    Expression* poly_call =
        mk::Call(t, mk::Id(t, callee_p), std::move(pass_args));

    auto make_poly_args = [&](Expression* target, int step) {
      std::vector<Expression*> args;
      args.reserve(1 + bfA.sig.params.size());
      args.push_back(target);
      for (size_t i = 0; i < bfA.sig.params.size(); ++i) {
        args.push_back(MakeInlineArg(ds, bfA.sig.params[i], arg_ctx,
                                     bfA.export_name, i, step));
      }
      return args;
    };

    std::vector<Statement*> pbody;
    pbody.push_back(mk::Const(
        t, poly_fn,
        mk::Function(t, "", std::move(pnames), {mk::Return(t, poly_call)})));
    pbody.push_back(mk::Const(t, fb_fn, mk::ArrowExpr(t, {}, mk::Num(t, 0))));
    Expression* target_b_expr =
        bfB != nullptr ? static_cast<Expression*>(mk::Cond(
                             t,
                             mk::Binary(t, BinaryOp::kStrictEq,
                                        mk::Unary(t, UnaryOp::kTypeof,
                                                  mk::Id(t, bfB->var_name)),
                                        mk::Str(t, "function")),
                             mk::Id(t, bfB->var_name), mk::Id(t, fb_fn)))
                       : static_cast<Expression*>(mk::Id(t, fb_fn));
    std::string_view alt_var = ds.b.FreshName("walt");
    pbody.push_back(mk::Const(t, alt_var, target_b_expr));
    if (ds.natives) {
      pbody.push_back(
          mk::ExprStmt(t, mk::Native(t, "PrepareFunctionForOptimization",
                                     {mk::Id(t, poly_fn)})));
    }
    for (int w = 0; w < warmup_calls; ++w) {
      pbody.push_back(GuardedTry(
          ds.b, {mk::ExprStmt(
                    t, mk::Call(t, mk::Id(t, poly_fn),
                                make_poly_args(mk::Id(t, bfA.var_name), w)))}));
    }
    if (ds.natives) {
      pbody.push_back(mk::ExprStmt(
          t,
          mk::Native(t, "OptimizeFunctionOnNextCall", {mk::Id(t, poly_fn)})));
      pbody.push_back(GuardedTry(
          ds.b, {mk::ExprStmt(
                    t, mk::Call(t, mk::Id(t, poly_fn),
                                make_poly_args(mk::Id(t, bfA.var_name), 0)))}));
    }
    // Switch to second target, triggering monomorphic guard deopt and
    // polymorphic feedback before re-optimizing.
    for (int w = 0; w < warmup_calls; ++w) {
      Expression* tgt =
          (w % 2 == 0) ? mk::Id(t, alt_var) : mk::Id(t, bfA.var_name);
      pbody.push_back(GuardedTry(
          ds.b, {mk::ExprStmt(t, mk::Call(t, mk::Id(t, poly_fn),
                                          make_poly_args(tgt, w)))}));
    }
    if (ds.natives) {
      pbody.push_back(
          mk::ExprStmt(t, mk::Native(t, "PrepareFunctionForOptimization",
                                     {mk::Id(t, poly_fn)})));
      pbody.push_back(mk::ExprStmt(
          t,
          mk::Native(t, "OptimizeFunctionOnNextCall", {mk::Id(t, poly_fn)})));
      pbody.push_back(GuardedTry(
          ds.b,
          {mk::ExprStmt(t,
                        mk::Call(t, mk::Id(t, poly_fn),
                                 make_poly_args(mk::Id(t, bfA.var_name), 1))),
           mk::ExprStmt(t, mk::Call(t, mk::Id(t, poly_fn),
                                    make_poly_args(mk::Id(t, alt_var), 2)))}));
    }
    out->push_back(IfFunctionGuard(t, bfA.var_name, std::move(pbody)));
  }

  // Multi-instance single caller exercising the per-JS-function Wasm instance
  // inlining restriction.
  if (bfB != nullptr) {
    std::string_view multi_fn = ds.b.FreshName("wjm");
    std::vector<std::string_view> pnames;
    std::vector<Expression*> args_a;
    std::vector<Expression*> args_b;
    std::vector<Expression*> call_vals;
    for (size_t i = 0; i < bfA.sig.params.size(); ++i) {
      std::string_view p = ds.b.FreshName("p");
      pnames.push_back(p);
      args_a.push_back(mk::Id(t, p));
      args_b.push_back(mk::Id(t, p));
      call_vals.push_back(
          MakeInlineArg(ds, bfA.sig.params[i], arg_ctx, bfA.export_name, i, 1));
    }
    std::string_view r0 = ds.b.FreshName("ra");
    std::string_view r1 = ds.b.FreshName("rb");
    std::vector<Statement*> mbody = {
        mk::Const(t, r0,
                  mk::Call(t, mk::Id(t, bfA.var_name), std::move(args_a))),
        mk::Const(t, r1,
                  mk::Call(t, mk::Id(t, bfB->var_name), std::move(args_b))),
        mk::Return(t, mk::Array(t, {mk::Id(t, r0), mk::Id(t, r1)})),
    };
    std::vector<Statement*> mdrv;
    mdrv.push_back(mk::Const(
        t, multi_fn, mk::Function(t, "", std::move(pnames), std::move(mbody))));
    if (ds.natives) {
      mdrv.push_back(
          mk::ExprStmt(t, mk::Native(t, "PrepareFunctionForOptimization",
                                     {mk::Id(t, multi_fn)})));
    }
    for (int w = 0; w < warmup_calls; ++w) {
      std::vector<Expression*> cargs;
      cargs.reserve(bfA.sig.params.size());
      for (size_t i = 0; i < bfA.sig.params.size(); ++i) {
        cargs.push_back(MakeInlineArg(ds, bfA.sig.params[i], arg_ctx,
                                      bfA.export_name, i, w));
      }
      mdrv.push_back(GuardedTry(
          ds.b, {mk::ExprStmt(
                    t, mk::Call(t, mk::Id(t, multi_fn), std::move(cargs)))}));
    }
    if (ds.natives) {
      mdrv.push_back(mk::ExprStmt(t, mk::Native(t, "OptimizeFunctionOnNextCall",
                                                {mk::Id(t, multi_fn)})));
      mdrv.push_back(
          GuardedTry(ds.b, {mk::ExprStmt(t, mk::Call(t, mk::Id(t, multi_fn),
                                                     std::move(call_vals)))}));
    }
    out->push_back(IfFunctionGuard(t, bfB->var_name, std::move(mdrv)));
  }

  // Mismatched-arity caller (fewer and extra JS arguments).
  if (r.Chance(kJsInlineMismatchArityChance()) && !bfA.sig.params.empty()) {
    std::string_view mis_fn = ds.b.FreshName("wjmis");
    std::vector<std::string_view> pnames;
    std::vector<Expression*> over_args;
    std::vector<Expression*> call_vals;
    for (size_t i = 0; i < bfA.sig.params.size(); ++i) {
      std::string_view p = ds.b.FreshName("p");
      pnames.push_back(p);
      over_args.push_back(mk::Id(t, p));
      call_vals.push_back(
          MakeInlineArg(ds, bfA.sig.params[i], arg_ctx, bfA.export_name, i, 2));
    }
    over_args.push_back(mk::Num(t, 9));
    over_args.push_back(mk::Num(t, 10));
    Expression* under = mk::Call(t, mk::Id(t, bfA.var_name), {});
    Expression* over =
        mk::Call(t, mk::Id(t, bfA.var_name), std::move(over_args));
    std::vector<Statement*> drv;
    drv.push_back(
        mk::Const(t, mis_fn,
                  mk::Function(t, "", std::move(pnames),
                               {mk::ExprStmt(t, under), mk::Return(t, over)})));
    if (ds.natives) {
      drv.push_back(
          mk::ExprStmt(t, mk::Native(t, "PrepareFunctionForOptimization",
                                     {mk::Id(t, mis_fn)})));
    }
    for (int w = 0; w < warmup_calls; ++w) {
      std::vector<Expression*> wargs;
      for (size_t i = 0; i < bfA.sig.params.size(); ++i) {
        wargs.push_back(MakeInlineArg(ds, bfA.sig.params[i], arg_ctx,
                                      bfA.export_name, i, w));
      }
      drv.push_back(GuardedTry(
          ds.b,
          {mk::ExprStmt(t, mk::Call(t, mk::Id(t, mis_fn), std::move(wargs)))}));
    }
    if (ds.natives) {
      drv.push_back(mk::ExprStmt(
          t, mk::Native(t, "OptimizeFunctionOnNextCall", {mk::Id(t, mis_fn)})));
      drv.push_back(GuardedTry(
          ds.b, {mk::ExprStmt(
                    t, mk::Call(t, mk::Id(t, mis_fn), std::move(call_vals)))}));
    }
    out->push_back(IfFunctionGuard(t, bfA.var_name, std::move(drv)));
  }

  // OSR loop caller (`%OptimizeOsr`) outside `try/catch`.
  if (ds.natives) {
    std::string_view osr_fn = ds.b.FreshName("wjosr");
    std::string_view acc = ds.b.FreshName("acc");
    std::string_view iter = ds.b.FreshName("i");
    const int osr_iters = kJsInlineOsrIters.AsInt();
    const int osr_at = std::min(osr_iters - 1, kJsInlineOsrAt.AsInt());

    std::vector<Expression*> loop_args;
    loop_args.reserve(bfA.sig.params.size());
    for (size_t i = 0; i < bfA.sig.params.size(); ++i) {
      const wasm::ValueType& pt = bfA.sig.params[i];
      if (pt.kind == wasm::ValueTypeKind::kI32) {
        loop_args.push_back(mk::Id(t, iter));
      } else {
        loop_args.push_back(
            MakeInlineArg(ds, pt, arg_ctx, bfA.export_name, i, 1));
      }
    }
    Statement* osr_if = mk::If(
        t,
        mk::Binary(t, BinaryOp::kStrictEq, mk::Id(t, iter),
                   mk::Num(t, static_cast<double>(osr_at))),
        mk::Block(t, {mk::ExprStmt(t, mk::Native(t, "OptimizeOsr", {}))}));
    Statement* call_step = mk::ExprStmt(
        t,
        mk::Assign(t, mk::Id(t, acc),
                   mk::Call(t, mk::Id(t, bfA.var_name), std::move(loop_args))));
    Statement* loop =
        mk::CountedLoop(t, iter, mk::Num(t, static_cast<double>(osr_iters)),
                        mk::Block(t, {osr_if, call_step}));
    std::vector<Statement*> drv = {
        mk::Const(t, osr_fn,
                  mk::Function(t, "", {},
                               {mk::Let(t, acc, mk::Num(t, 0)), loop,
                                mk::Return(t, mk::Id(t, acc))})),
        mk::ExprStmt(t, mk::Native(t, "PrepareFunctionForOptimization",
                                   {mk::Id(t, osr_fn)})),
        GuardedTry(ds.b, {mk::ExprStmt(t, mk::Call(t, mk::Id(t, osr_fn), {}))}),
    };
    out->push_back(IfFunctionGuard(t, bfA.var_name, std::move(drv)));
  }

  // Inside-`try` contrast caller so bailouts on `try/catch` stay exercised.
  if (r.Chance(kJsInlineTryCallerChance())) {
    std::string_view try_fn = ds.b.FreshName("wjtry");
    std::vector<std::string_view> pnames;
    std::vector<Expression*> inner_args;
    std::vector<Expression*> outer_args;
    for (size_t i = 0; i < bfA.sig.params.size(); ++i) {
      std::string_view p = ds.b.FreshName("p");
      pnames.push_back(p);
      inner_args.push_back(mk::Id(t, p));
      outer_args.push_back(
          MakeInlineArg(ds, bfA.sig.params[i], arg_ctx, bfA.export_name, i, 1));
    }
    Statement* try_ret = mk::Try(
        t,
        {mk::Return(
            t, mk::Call(t, mk::Id(t, bfA.var_name), std::move(inner_args)))},
        ds.b.FreshName("e"), {mk::Return(t, mk::Num(t, 0))});
    std::vector<Statement*> drv;
    drv.push_back(mk::Const(t, try_fn,
                            mk::Function(t, "", std::move(pnames), {try_ret})));
    if (ds.natives) {
      drv.push_back(
          mk::ExprStmt(t, mk::Native(t, "PrepareFunctionForOptimization",
                                     {mk::Id(t, try_fn)})));
    }
    for (int w = 0; w < warmup_calls; ++w) {
      std::vector<Expression*> wargs;
      for (size_t i = 0; i < bfA.sig.params.size(); ++i) {
        wargs.push_back(MakeInlineArg(ds, bfA.sig.params[i], arg_ctx,
                                      bfA.export_name, i, w));
      }
      drv.push_back(GuardedTry(
          ds.b,
          {mk::ExprStmt(t, mk::Call(t, mk::Id(t, try_fn), std::move(wargs)))}));
    }
    if (ds.natives) {
      drv.push_back(mk::ExprStmt(
          t, mk::Native(t, "OptimizeFunctionOnNextCall", {mk::Id(t, try_fn)})));
      drv.push_back(
          GuardedTry(ds.b, {mk::ExprStmt(t, mk::Call(t, mk::Id(t, try_fn),
                                                     std::move(outer_args)))}));
    }
    out->push_back(IfFunctionGuard(t, bfA.var_name, std::move(drv)));
  }
}

}  // namespace

namespace wasm_js_drive {

// Mode 11: JS-to-Wasm and Wasm-to-JS inlining, boundary checks, deopt probes
// and GC roundtrips.
bool EmitJsInlineMode(DriveState& ds, TargetBinding& binding,
                      const CompileOptionsInfo& compile_opts,
                      std::vector<Statement*>* out, std::string* detail) {
  Tree* t = ds.tree();
  Random& r = ds.rng();

  wasm::InlineSuiteResult suite;
  std::shared_ptr<const wasm::ModuleAnalysis> updated_analysis;
  bool appended = false;
  if (binding.lit != nullptr && r.Chance(kJsInlineAppendChance())) {
    wasm::InlineEditTunables icfg;
    icfg.max_defined_functions = kJsInlineAppendMaxFuncs.AsInt();
    icfg.max_inline_body_bytes = kJsInlineMaxBodyBytes.AsInt();
    icfg.boundary_near_extra_bytes = kJsInlineBoundaryNearExtraBytes.AsInt();
    icfg.boundary_large_bytes = kJsInlineBoundaryLargeBytes.AsInt();
    icfg.min_suite_room = kJsInlineMinSuiteRoom.AsInt();
    icfg.array_producer_min_room = kJsInlineArrayProducerMinRoom.AsInt();
    if (wasm::AppendInlineCandidateSuite(binding.lit->bytes, ds.analysis, r,
                                         icfg, &suite)) {
      updated_analysis = wasm::AnalyzeModule(suite.bytes);
      if (updated_analysis != nullptr) {
        binding.lit->bytes = suite.bytes;
        if (binding.cloned_lit != nullptr) {
          binding.cloned_lit->bytes = suite.bytes;
        }
        appended = true;
      }
    }
  }

  const wasm::ModuleAnalysis& active_analysis =
      updated_analysis != nullptr ? *updated_analysis : ds.analysis;
  DriveState lds{ds.b, active_analysis, ds.numbers, ds.natives, {}, {}, {}};
  const CompileOptionsInfo active_opts =
      updated_analysis != nullptr ? DetectCompileOptions(active_analysis)
                                  : compile_opts;

  ImportBuildOptions imp_opts;
  imp_opts.match_well_known_imports = true;
  imp_opts.match_well_known_imports_chance = kJsInlineWkiMatchChance();
  BuiltImportObject built = BuildRuntimeImports(lds, active_opts, imp_opts);
  for (Statement* s : built.setup_stmts) {
    out->push_back(s);
  }

  std::string_view modA;
  std::string_view expA;
  EmitFreshInstance(lds, binding.bytes_var, active_opts, false,
                    built.import_obj_var, &modA, &expA, out);

  std::string_view expB;
  if (r.Chance(kJsInlineMultiInstChance())) {
    std::string_view modB;
    EmitFreshInstance(lds, binding.bytes_var, active_opts, false,
                      built.import_obj_var, &modB, &expB, out);
  }

  CaptureExportedRefGlobals(lds, expA, out);
  std::vector<BoundFuncExport> funcsA =
      CollectExportedFunctions(active_analysis);
  std::vector<BoundFuncExport> funcsB;

  InlineArgContext arg_ctx;
  if (!funcsA.empty()) {
    BindExportedFunctions(lds, expA, &funcsA, out);
    if (!expB.empty()) {
      funcsB = CollectExportedFunctions(active_analysis);
      BindExportedFunctions(lds, expB, &funcsB, out);
    }

    auto find_export = [&](const std::string& name) -> size_t {
      if (name.empty()) {
        return SIZE_MAX;
      }
      for (size_t i = 0; i < funcsA.size(); ++i) {
        if (funcsA[i].export_name == name) {
          return i;
        }
      }
      return SIZE_MAX;
    };

    auto capture_producer = [&](const std::string& name,
                                std::string_view* var_out) {
      const size_t pidx = find_export(name);
      if (pidx == SIZE_MAX) {
        return;
      }
      std::string_view v = ds.b.FreshName("wgc");
      out->push_back(mk::Let(t, v, mk::Null(t)));
      out->push_back(IfFunctionGuard(
          t, funcsA[pidx].var_name,
          {GuardedTry(
              ds.b,
              {mk::ExprStmt(
                  t, mk::Assign(t, mk::Id(t, v),
                                mk::Call(t, mk::Id(t, funcsA[pidx].var_name),
                                         {})))})}));
      lds.gc_refs.push_back(CapturedRef{
          v, wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kExternRef)});
      *var_out = v;
    };
    capture_producer(suite.gc_producer_export, &arg_ctx.struct_gc_var);
    capture_producer(suite.gc_arr_producer_export, &arg_ctx.array_gc_var);
    arg_ctx.array_export = suite.tf_array_export;

    std::vector<size_t> inline_targets;
    std::vector<bool> picked(funcsA.size(), false);
    auto add_named = [&](const std::string& name) {
      const size_t idx = find_export(name);
      if (idx != SIZE_MAX && !picked[idx] &&
          lds.IsCallableSignature(funcsA[idx].sig)) {
        picked[idx] = true;
        inline_targets.push_back(idx);
      }
    };
    add_named(suite.tf_struct_export);
    add_named(suite.tf_array_export);
    add_named(suite.tl_arith_export);
    add_named(suite.tl_i31_export);

    // Add extra existing wrapper-inlineable exports not from the suite.
    const size_t existing_cap =
        inline_targets.size() +
        static_cast<size_t>(kJsInlineMaxExistingExports.AsInt());
    const uint32_t max_body =
        static_cast<uint32_t>(kJsInlineMaxBodyBytes.AsInt());
    for (size_t i = 0;
         i < funcsA.size() && inline_targets.size() < existing_cap; ++i) {
      if (!picked[i] && funcsA[i].can_inline_wrapper &&
          funcsA[i].export_name != suite.gc_producer_export &&
          funcsA[i].export_name != suite.gc_arr_producer_export &&
          funcsA[i].is_defined && funcsA[i].body_size <= max_body &&
          lds.IsCallableSignature(funcsA[i].sig)) {
        picked[i] = true;
        inline_targets.push_back(i);
      }
    }
    for (size_t i = 0;
         i < funcsA.size() && inline_targets.size() < existing_cap; ++i) {
      if (!picked[i] && funcsA[i].can_inline_wrapper &&
          funcsA[i].export_name != suite.gc_producer_export &&
          funcsA[i].export_name != suite.gc_arr_producer_export &&
          lds.IsCallableSignature(funcsA[i].sig)) {
        picked[i] = true;
        inline_targets.push_back(i);
      }
    }

    const int warmup_calls = kJsInlineWarmupCalls.AsInt();
    const bool deopt_probes = r.Chance(kJsInlineDeoptChance());
    for (size_t idx : inline_targets) {
      EmitInlineCallerForExport(lds, funcsA[idx], arg_ctx, warmup_calls,
                                deopt_probes, out);
    }

    // Exercise boundary cases (size, unsupported ops, unsupported signatures).
    std::vector<size_t> boundary_targets;
    const size_t max_bnd =
        static_cast<size_t>(kJsInlineBoundaryMaxExports.AsInt());
    for (const std::string& bname : suite.boundary_exports) {
      const size_t idx = find_export(bname);
      if (idx != SIZE_MAX && !picked[idx] &&
          lds.IsCallableSignature(funcsA[idx].sig) &&
          boundary_targets.size() < max_bnd) {
        picked[idx] = true;
        boundary_targets.push_back(idx);
      }
    }
    for (size_t i = 0; i < funcsA.size() && boundary_targets.size() < max_bnd;
         ++i) {
      if (!picked[i] && !funcsA[i].can_inline_wrapper &&
          lds.IsCallableSignature(funcsA[i].sig)) {
        picked[i] = true;
        boundary_targets.push_back(i);
      }
    }
    for (size_t idx : boundary_targets) {
      EmitInlineCallerForExport(lds, funcsA[idx], arg_ctx, warmup_calls, false,
                                out);
    }

    size_t primary_idx = SIZE_MAX;
    if (!inline_targets.empty()) {
      primary_idx = inline_targets[0];
    } else if (!boundary_targets.empty()) {
      primary_idx = boundary_targets[0];
    } else {
      for (size_t i = 0; i < funcsA.size(); ++i) {
        if (lds.IsCallableSignature(funcsA[i].sig)) {
          primary_idx = i;
          break;
        }
      }
    }
    if (primary_idx != SIZE_MAX) {
      const BoundFuncExport* bfB =
          (primary_idx < funcsB.size()) ? &funcsB[primary_idx] : nullptr;
      EmitPolymorphicAndMultiCallers(lds, funcsA[primary_idx], bfB, arg_ctx,
                                     warmup_calls, out);
    }

    EmitGcObjectJsOps(lds, out);
  }

  const WasmProgramStats cur_stats = CollectWasmProgramStats(lds.b);
  size_t mod_count = cur_stats.module_literals;
  const size_t max_mods = static_cast<size_t>(MaxProgramModules());
  const bool wki_fits = mod_count + 2 <= max_mods;
  const bool did_wki = wki_fits && r.Chance(kJsInlineWkiChance());
  if (did_wki) {
    EmitWkiCompanionDriver(lds, out);
    mod_count += 2;
  }
  const bool did_ext_wki = kJsInlineExtWkiChance() > 0.0 &&
                           mod_count + 1 <= max_mods &&
                           r.Chance(kJsInlineExtWkiChance());
  if (did_ext_wki) {
    EmitExtWkiCompanionDriver(lds, out);
    mod_count += 1;
  }
  const bool did_proto = kJsInlineProtoChance() > 0.0 &&
                         mod_count + 1 <= max_mods &&
                         r.Chance(kJsInlineProtoChance());
  if (did_proto) {
    EmitJsPrototypesCompanionDriver(lds, out);
  }
  if (funcsA.empty() && !did_wki && !did_ext_wki && !did_proto) {
    return false;
  }

  if (r.Chance(GcChance())) {
    out->push_back(MaybeGcStmt(lds.b));
  }
  *detail = StringPrintf(
      "WasmJsDrive js-inline (%s%s%s%s%s)", appended ? "suite" : "orig",
      expB.empty() ? "" : "+multi", did_wki ? "+wki" : "",
      did_ext_wki ? "+ext_wki" : "", did_proto ? "+proto" : "");
  return true;
}

}  // namespace wasm_js_drive
}  // namespace redline
