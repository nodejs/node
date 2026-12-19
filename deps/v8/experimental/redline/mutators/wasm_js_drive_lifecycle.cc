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
using wasm_js_drive::MaybeEmitJsApiProbes;
using wasm_js_drive::PickPreferredCallable;

// Worker thread tunables.
REDLINE_TUNABLE(kWorkerMemMaxPages,
                "mutators.WasmJsDrive.max_worker_memory_pages", 4, 2, 64,
                "maximum pages of shared memory used with Worker threads");
REDLINE_TUNABLE(kWorkerWaitTimeoutMs,
                "mutators.WasmJsDrive.worker_wait_timeout_ms", 20, 1, 200,
                "Atomics.wait timeout in milliseconds for worker coordination");
REDLINE_TUNABLE(kWorkerMaxCalls, "mutators.WasmJsDrive.max_worker_calls", 2, 1,
                8, "maximum exports invoked inside one worker");
REDLINE_TUNABLE(kWorkerTerminateDuringChance,
                "mutators.WasmJsDrive.worker_terminate_during_chance", 0.5, 0.0,
                1.0, "probability of terminating a worker while it is active");

// Memory and buffer life-cycle tunables.
REDLINE_TUNABLE(kLifecycleMemMaxPages,
                "mutators.WasmJsDrive.max_standalone_memory_pages", 4, 2, 64,
                "maximum pages of standalone constructed memories");
REDLINE_TUNABLE(kTransferBytes, "mutators.WasmJsDrive.transfer_bytes", 64, 8,
                4096, "byte size of ArrayBuffer used in transfer and detach");
REDLINE_TUNABLE(kTableCrossCalls, "mutators.WasmJsDrive.table_cross_calls", 2,
                1, 8, "number of cross-instance table.get invocations");

// Module life-cycle tunables.
REDLINE_TUNABLE(kLifecycleInstances, "mutators.WasmJsDrive.lifecycle_instances",
                5, 2, 16,
                "number of instances built before dropping references");
REDLINE_TUNABLE(kLifecycleWarmupCalls,
                "mutators.WasmJsDrive.lifecycle_warmup_calls", 4, 1, 32,
                "warmup calls run while an async compile is pending");
REDLINE_TUNABLE(kLifecycleCodeGcChance,
                "mutators.WasmJsDrive.lifecycle_code_gc_chance", 0.85, 0.0, 1.0,
                "probability of calling code GC natives after dropping refs");

void EmitMemoryBufferLifecycle(DriveState& ds, Expression* mem_expr, bool is_64,
                               bool is_shared, bool has_max,
                               std::vector<Statement*>* out) {
  Tree* t = ds.tree();
  std::string_view mvar = ds.b.FreshName("wmem");
  std::string_view old_buf = ds.b.FreshName("wob");
  std::string_view u8_var = ds.b.FreshName("wu8");
  std::string_view dv_var = ds.b.FreshName("wdv");
  Expression* delta = MakeLimitValue(t, 1, is_64);

  std::vector<Statement*> steps;
  steps.push_back(mk::Const(t, mvar, mem_expr));
  steps.push_back(
      mk::Const(t, old_buf, mk::Member(t, mk::Id(t, mvar), "buffer")));
  steps.push_back(mk::Const(
      t, u8_var, mk::New(t, mk::Id(t, "Uint8Array"), {mk::Id(t, old_buf)})));
  steps.push_back(mk::Const(
      t, dv_var, mk::New(t, mk::Id(t, "DataView"), {mk::Id(t, old_buf)})));
  if (!is_shared) {
    steps.push_back(mk::If(
        t,
        mk::Binary(t, BinaryOp::kGreaterThan,
                   mk::Member(t, mk::Id(t, u8_var), "length"), mk::Num(t, 0)),
        mk::Block(t, {mk::ExprStmt(t, mk::Assign(t,
                                                 mk::Index(t, mk::Id(t, u8_var),
                                                           mk::Num(t, 0)),
                                                 mk::Num(t, 17)))})));
  }
  steps.push_back(GuardedTry(
      ds.b,
      {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, mvar), "grow", {delta}))}));
  steps.push_back(mk::ExprStmt(t, mk::Member(t, mk::Id(t, u8_var), "length")));
  steps.push_back(
      mk::ExprStmt(t, mk::Member(t, mk::Id(t, old_buf), "detached")));
  steps.push_back(GuardedTry(
      ds.b, {mk::ExprStmt(t, mk::Member(t, mk::Id(t, dv_var), "byteLength"))}));
  steps.push_back(mk::ExprStmt(
      t, mk::Member(t,
                    mk::New(t, mk::Id(t, "Uint8Array"),
                            {mk::Member(t, mk::Id(t, mvar), "buffer")}),
                    "length")));

  if (!is_shared && has_max) {
    std::string_view rb_var = ds.b.FreshName("wrb");
    std::string_view ru8_var = ds.b.FreshName("wru");
    std::string_view rdv_var = ds.b.FreshName("wrdv");
    std::string_view fb_var = ds.b.FreshName("wfb");
    Expression* delta2 = MakeLimitValue(t, 1, is_64);
    Expression* delta3 = MakeLimitValue(t, 1, is_64);
    steps.push_back(GuardedTry(
        ds.b,
        {mk::Const(t, rb_var,
                   mk::CallMethod(t, mk::Id(t, mvar), "toResizableBuffer", {})),
         mk::ExprStmt(t, mk::Member(t, mk::Id(t, rb_var), "maxByteLength")),
         mk::ExprStmt(t, mk::Member(t, mk::Id(t, rb_var), "resizable")),
         mk::Const(t, ru8_var,
                   mk::New(t, mk::Id(t, "Uint8Array"), {mk::Id(t, rb_var)})),
         mk::Const(t, rdv_var,
                   mk::New(t, mk::Id(t, "DataView"), {mk::Id(t, rb_var)})),
         mk::ExprStmt(t, mk::Member(t, mk::Id(t, ru8_var), "length")),
         GuardedTry(ds.b, {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, mvar),
                                                          "grow", {delta2}))}),
         mk::ExprStmt(t, mk::Member(t, mk::Id(t, ru8_var), "length")),
         mk::ExprStmt(t, mk::Member(t, mk::Id(t, rdv_var), "byteLength")),
         mk::Const(
             t, fb_var,
             mk::CallMethod(t, mk::Id(t, mvar), "toFixedLengthBuffer", {})),
         mk::ExprStmt(t, mk::Member(t, mk::Id(t, fb_var), "resizable")),
         GuardedTry(ds.b,
                    {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, mvar), "grow",
                                                    {delta3}))})}));
  }
  out->push_back(GuardedTry(ds.b, std::move(steps)));
}

void EmitTableCrossLifecycle(DriveState& ds, Expression* tab_expr,
                             bool is_table64, std::string_view fn_a_var,
                             const wasm::FunctionSigInfo* sig_a,
                             std::string_view fn_b_var,
                             std::vector<Statement*>* out) {
  Tree* t = ds.tree();
  std::string_view tvar = ds.b.FreshName("wtab");
  std::vector<Statement*> steps;
  steps.push_back(mk::Const(t, tvar, tab_expr));
  steps.push_back(mk::ExprStmt(t, mk::Member(t, mk::Id(t, tvar), "length")));
  Expression* zero_idx = MakeLimitValue(t, 0, is_table64);
  Expression* one_idx = MakeLimitValue(t, 1, is_table64);
  Expression* grow_delta = MakeLimitValue(t, 1, is_table64);
  Expression* init_fn_a = !fn_a_var.empty()
                              ? static_cast<Expression*>(mk::Id(t, fn_a_var))
                              : static_cast<Expression*>(mk::Null(t));
  auto make_init_fn_b = [&]() -> Expression* {
    return !fn_b_var.empty() ? static_cast<Expression*>(mk::Id(t, fn_b_var))
                             : static_cast<Expression*>(mk::Null(t));
  };

  steps.push_back(GuardedTry(
      ds.b, {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, tvar), "set",
                                            {zero_idx, make_init_fn_b()}))}));
  steps.push_back(GuardedTry(
      ds.b, {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, tvar), "grow",
                                            {grow_delta, init_fn_a}))}));
  steps.push_back(GuardedTry(
      ds.b, {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, tvar), "set",
                                            {one_idx, make_init_fn_b()}))}));

  const int cross_calls = kTableCrossCalls.AsInt();
  for (int i = 0; i < cross_calls; ++i) {
    std::string_view got_fn = ds.b.FreshName("wtfn");
    Expression* get_idx =
        MakeLimitValue(t, static_cast<uint64_t>(i % 2), is_table64);
    std::vector<Expression*> call_args = sig_a != nullptr
                                             ? ds.MakeArgsForSig(*sig_a, i > 0)
                                             : std::vector<Expression*>{};
    std::vector<Statement*> call_body = {
        mk::Const(t, got_fn,
                  mk::CallMethod(t, mk::Id(t, tvar), "get", {get_idx})),
        IfFunctionGuard(
            t, got_fn,
            {GuardedTry(ds.b,
                        {mk::ExprStmt(t, mk::Call(t, mk::Id(t, got_fn),
                                                  std::move(call_args)))})}),
    };
    steps.push_back(GuardedTry(ds.b, std::move(call_body)));
  }
  out->push_back(GuardedTry(ds.b, std::move(steps)));
}

}  // namespace

namespace wasm_js_drive {

// Mode 6: Worker threads sharing a Wasm module and shared memory via Atomics.
bool EmitWorkerThreadsMode(DriveState& ds, const TargetBinding& binding,
                           const CompileOptionsInfo& compile_opts,
                           std::vector<Statement*>* out, std::string* detail) {
  Tree* t = ds.tree();
  Random& r = ds.rng();

  BuiltImportObject built =
      BuildRuntimeImports(ds, compile_opts, ImportBuildOptions{});
  for (Statement* s : built.setup_stmts) {
    out->push_back(s);
  }

  std::string_view mod_var;
  std::string_view exp_var;
  EmitFreshInstance(ds, binding.bytes_var, compile_opts, false,
                    built.import_obj_var, &mod_var, &exp_var, out);

  std::vector<BoundFuncExport> main_funcs =
      CollectExportedFunctions(ds.analysis);
  BindExportedFunctions(ds, exp_var, &main_funcs, out);

  // Build shared coordination memory and reuse imported shared memory when any.
  const int max_pages = kWorkerMemMaxPages.AsInt();
  std::string_view sh_var = ds.b.FreshName("wsh");
  out->push_back(mk::Let(t, sh_var, mk::Null(t)));
  out->push_back(GuardedTry(
      ds.b,
      {mk::ExprStmt(
          t,
          mk::Assign(
              t, mk::Id(t, sh_var),
              mk::New(
                  t, mk::Member(t, mk::Id(t, "WebAssembly"), "Memory"),
                  {mk::Object(
                      t, {mk::Prop(t, "initial", mk::Num(t, 1)),
                          mk::Prop(t, "maximum",
                                   mk::Num(t, static_cast<double>(max_pages))),
                          mk::Prop(t, "shared", mk::Bool(t, true))})})))}));
  std::string_view ia_var = ds.b.FreshName("wia");
  out->push_back(mk::Let(t, ia_var, mk::Null(t)));
  out->push_back(GuardedTry(
      ds.b,
      {mk::ExprStmt(t, mk::Assign(t, mk::Id(t, ia_var),
                                  mk::New(t, mk::Id(t, "Int32Array"),
                                          {mk::Member(t, mk::Id(t, sh_var),
                                                      "buffer")})))}));

  // Build self-contained worker AST with guaranteed reply on completion.
  std::string_view e_param = ds.b.FreshName("we");
  std::string_view data_var = ds.b.FreshName("wd");
  std::string_view wmod_var = ds.b.FreshName("wm");
  std::string_view wmem_var = ds.b.FreshName("wmem");
  std::string_view wmod_mem_var = ds.b.FreshName("wsm");
  std::string_view wia_var = ds.b.FreshName("wia");
  std::string_view winst_var = ds.b.FreshName("wi");
  std::string_view wexp_var = ds.b.FreshName("wex");

  std::vector<Statement*> worker_try;
  worker_try.push_back(
      mk::Const(t, data_var, mk::Member(t, mk::Id(t, e_param), "data")));
  worker_try.push_back(
      mk::Const(t, wmod_var, mk::Member(t, mk::Id(t, data_var), "mod")));
  worker_try.push_back(
      mk::Const(t, wmem_var, mk::Member(t, mk::Id(t, data_var), "mem")));
  worker_try.push_back(
      mk::Const(t, wmod_mem_var, mk::Member(t, mk::Id(t, data_var), "modMem")));
  worker_try.push_back(mk::ExprStmt(
      t, mk::Assign(t, mk::Id(t, wia_var),
                    mk::New(t, mk::Id(t, "Int32Array"),
                            {mk::Member(t, mk::Id(t, wmem_var), "buffer")}))));

  DriveState worker_ds{ds.b, ds.analysis, ds.numbers, ds.natives, {}, {}, {}};
  ImportBuildOptions worker_imp_opts;
  worker_imp_opts.shared_memory_override_var = wmod_mem_var;
  BuiltImportObject wbuilt =
      BuildRuntimeImports(worker_ds, compile_opts, worker_imp_opts);
  for (Statement* s : wbuilt.setup_stmts) {
    worker_try.push_back(s);
  }
  worker_try.push_back(mk::Const(
      t, winst_var,
      mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"),
              {mk::Id(t, wmod_var), mk::Id(t, wbuilt.import_obj_var)})));
  worker_try.push_back(
      mk::Const(t, wexp_var, mk::Member(t, mk::Id(t, winst_var), "exports")));

  std::vector<BoundFuncExport> worker_funcs =
      CollectExportedFunctions(ds.analysis);
  BindExportedFunctions(worker_ds, wexp_var, &worker_funcs, &worker_try);
  int worker_calls = 0;
  const int max_worker_calls = kWorkerMaxCalls.AsInt();
  for (const BoundFuncExport& bf : worker_funcs) {
    if (worker_calls >= max_worker_calls ||
        !worker_ds.IsCallableSignature(bf.sig)) {
      continue;
    }
    ++worker_calls;
    worker_try.push_back(MakeCallFnStmt(worker_ds, bf.var_name, bf.sig));
  }

  const int wait_ms = kWorkerWaitTimeoutMs.AsInt();
  Expression* ready_cond = mk::Logical(
      t, fast::LogicalOp::kAnd, mk::Id(t, wia_var),
      mk::Binary(t, BinaryOp::kGreaterThanEq,
                 mk::Member(t, mk::Id(t, wia_var), "length"), mk::Num(t, 2)));
  std::vector<Statement*> sync_steps = {
      mk::ExprStmt(t, mk::CallMethod(
                          t, mk::Id(t, "Atomics"), "store",
                          {mk::Id(t, wia_var), mk::Num(t, 0), mk::Num(t, 1)})),
      mk::ExprStmt(t, mk::CallMethod(
                          t, mk::Id(t, "Atomics"), "notify",
                          {mk::Id(t, wia_var), mk::Num(t, 0), mk::Num(t, 1)})),
      mk::ExprStmt(
          t, mk::CallMethod(t, mk::Id(t, "Atomics"), "wait",
                            {mk::Id(t, wia_var), mk::Num(t, 1), mk::Num(t, 0),
                             mk::Num(t, static_cast<double>(wait_ms))})),
      mk::ExprStmt(
          t, mk::Member(t,
                        mk::New(t, mk::Id(t, "Int32Array"),
                                {mk::Member(t, mk::Id(t, wmem_var), "buffer")}),
                        "byteLength")),
  };
  worker_try.push_back(
      mk::If(t, ready_cond, mk::Block(t, std::move(sync_steps))));
  if (!worker_funcs.empty() &&
      worker_ds.IsCallableSignature(worker_funcs[0].sig)) {
    worker_try.push_back(MakeCallFnStmt(worker_ds, worker_funcs[0].var_name,
                                        worker_funcs[0].sig,
                                        /*prefer_alt=*/true));
  }

  Expression* reply_val = mk::Cond(
      t,
      mk::Logical(t, fast::LogicalOp::kAnd, mk::Id(t, wia_var),
                  mk::Binary(t, BinaryOp::kGreaterThan,
                             mk::Member(t, mk::Id(t, wia_var), "length"),
                             mk::Num(t, 0))),
      mk::CallMethod(t, mk::Id(t, "Atomics"), "load",
                     {mk::Id(t, wia_var), mk::Num(t, 0)}),
      mk::Num(t, 0));
  std::vector<Statement*> fin_body = {mk::Try(
      t, {mk::ExprStmt(t, mk::Call(t, mk::Id(t, "postMessage"), {reply_val}))},
      ds.b.FreshName("e"),
      {GuardedTry(ds.b, {mk::ExprStmt(t, mk::Call(t, mk::Id(t, "postMessage"),
                                                  {mk::Num(t, 0)}))})})};
  std::vector<Statement*> onmsg_body = {
      mk::Let(t, wia_var, mk::Null(t)),
      mk::Try(t, std::move(worker_try), ds.b.FreshName("e"), {}, &fin_body),
  };
  std::vector<Statement*> wfn_body = {
      mk::ExprStmt(
          t, mk::Assign(t, mk::Member(t, mk::Id(t, "globalThis"), "onmessage"),
                        mk::Function(t, "", {e_param}, std::move(onmsg_body)))),
  };
  Expression* worker_fn = mk::Function(t, "", {}, std::move(wfn_body));
  Expression* worker_opts =
      mk::Object(t, {mk::Prop(t, "type", mk::Str(t, "function"))});

  std::string_view w_var = ds.b.FreshName("ww");
  std::string_view worker_mod_mem_var;
  bool worker_mod_mem_is64 = false;
  if (!built.shared_memories.empty() &&
      built.shared_memories[0].index < ds.analysis.memories.size() &&
      ds.analysis.memories[built.shared_memories[0].index].is_shared) {
    worker_mod_mem_var = built.shared_memories[0].var_name;
    worker_mod_mem_is64 =
        ds.analysis.memories[built.shared_memories[0].index].is_memory64;
  }
  Expression* mod_mem_expr =
      !worker_mod_mem_var.empty()
          ? static_cast<Expression*>(mk::Id(t, worker_mod_mem_var))
          : static_cast<Expression*>(mk::Null(t));
  Expression* post_payload =
      mk::Object(t, {mk::Prop(t, "mod", mk::Id(t, mod_var)),
                     mk::Prop(t, "mem", mk::Id(t, sh_var)),
                     mk::Prop(t, "modMem", mod_mem_expr)});

  const bool terminate_during = r.Chance(kWorkerTerminateDuringChance());
  std::vector<Statement*> main_work = {
      mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, w_var), "postMessage",
                                     {post_payload})),
      mk::If(
          t,
          mk::Logical(t, fast::LogicalOp::kAnd, mk::Id(t, ia_var),
                      mk::Binary(t, BinaryOp::kGreaterThanEq,
                                 mk::Member(t, mk::Id(t, ia_var), "length"),
                                 mk::Num(t, 2))),
          mk::Block(
              t, {mk::ExprStmt(
                      t, mk::CallMethod(
                             t, mk::Id(t, "Atomics"), "wait",
                             {mk::Id(t, ia_var), mk::Num(t, 0), mk::Num(t, 0),
                              mk::Num(t, static_cast<double>(wait_ms))})),
                  GuardedTry(ds.b,
                             {mk::ExprStmt(
                                 t, mk::CallMethod(t, mk::Id(t, sh_var), "grow",
                                                   {mk::Num(t, 1)}))})})),
  };
  if (!worker_mod_mem_var.empty()) {
    main_work.push_back(GuardedTry(
        ds.b,
        {mk::ExprStmt(
            t, mk::CallMethod(t, mk::Id(t, worker_mod_mem_var), "grow",
                              {MakeLimitValue(t, 1, worker_mod_mem_is64)}))}));
  }
  for (const BoundFuncExport& bf : main_funcs) {
    if (ds.IsCallableSignature(bf.sig)) {
      main_work.push_back(MakeCallFnStmt(ds, bf.var_name, bf.sig));
      break;
    }
  }
  main_work.push_back(mk::If(
      t,
      mk::Logical(t, fast::LogicalOp::kAnd, mk::Id(t, ia_var),
                  mk::Binary(t, BinaryOp::kGreaterThanEq,
                             mk::Member(t, mk::Id(t, ia_var), "length"),
                             mk::Num(t, 2))),
      mk::Block(
          t, {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, "Atomics"), "store",
                                             {mk::Id(t, ia_var), mk::Num(t, 1),
                                              mk::Num(t, 1)})),
              mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, "Atomics"), "notify",
                                             {mk::Id(t, ia_var), mk::Num(t, 1),
                                              mk::Num(t, 1)}))})));
  if (terminate_during) {
    main_work.push_back(mk::ExprStmt(
        t, mk::CallMethod(t, mk::Id(t, w_var),
                          r.Coin() ? "terminate" : "terminateAndWait", {})));
  } else {
    main_work.push_back(
        mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, w_var), "getMessage", {})));
    main_work.push_back(mk::ExprStmt(
        t, mk::CallMethod(t, mk::Id(t, w_var), "terminateAndWait", {})));
  }

  std::vector<Statement*> cleanup = {GuardedTry(
      ds.b, {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, w_var),
                                            "terminateAndWait", {}))})};
  std::vector<Statement*> worker_block = {
      mk::Const(t, w_var,
                mk::New(t, mk::Id(t, "Worker"), {worker_fn, worker_opts})),
      mk::Try(t, std::move(main_work), ds.b.FreshName("e"), {}, &cleanup),
  };

  Expression* has_worker =
      mk::Binary(t, BinaryOp::kStrictEq,
                 mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, "Worker")),
                 mk::Str(t, "function"));
  out->push_back(
      mk::If(t, has_worker,
             mk::Block(t, {GuardedTry(ds.b, std::move(worker_block))})));
  *detail = StringPrintf("WasmJsDrive worker-threads (term=%d)",
                         terminate_during ? 1 : 0);
  return true;
}

// Mode 7: Memory, resizable buffer, transfer, detach and cross-instance table
// life-cycle operations.
bool EmitMemoryLifecycleMode(DriveState& ds, const TargetBinding& binding,
                             const CompileOptionsInfo& compile_opts,
                             std::vector<Statement*>* out,
                             std::string* detail) {
  Tree* t = ds.tree();

  BuiltImportObject built =
      BuildRuntimeImports(ds, compile_opts, ImportBuildOptions{});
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
  if (Expression* opts_expr = BuildCompileOptionsExpr(t, compile_opts, false)) {
    mod_args.push_back(opts_expr);
  }
  std::string_view inst_a = ds.b.FreshName("wia");
  std::string_view inst_b = ds.b.FreshName("wib");
  out->push_back(GuardedTry(
      ds.b,
      {mk::ExprStmt(
           t, mk::Assign(
                  t, mk::Id(t, mod_var),
                  mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Module"),
                          std::move(mod_args)))),
       mk::Const(
           t, inst_a,
           mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"),
                   {mk::Id(t, mod_var), mk::Id(t, built.import_obj_var)})),
       mk::Const(
           t, inst_b,
           mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"),
                   {mk::Id(t, mod_var), mk::Id(t, built.import_obj_var)})),
       mk::ExprStmt(t, mk::Assign(t, mk::Id(t, exp_a),
                                  mk::Member(t, mk::Id(t, inst_a), "exports"))),
       mk::ExprStmt(t,
                    mk::Assign(t, mk::Id(t, exp_b),
                               mk::Member(t, mk::Id(t, inst_b), "exports")))}));

  CaptureExportedRefGlobals(ds, exp_a, out);
  std::vector<BoundFuncExport> funcs_a = CollectExportedFunctions(ds.analysis);
  std::vector<BoundFuncExport> funcs_b = CollectExportedFunctions(ds.analysis);
  BindExportedFunctions(ds, exp_a, &funcs_a, out);
  for (BoundFuncExport& bf : funcs_b) {
    bf.var_name = ds.b.FreshName("wfb");
    out->push_back(
        mk::Const(t, bf.var_name, OwnPropAccess(t, exp_b, bf.export_name)));
  }

  // Exercise exported memories (including multi-memory modules).
  const int max_res = MaxResources();
  int mem_done = 0;
  std::string_view first_exp_mem_expr_var;
  for (const wasm::ExportInfo& exp : ds.analysis.exports) {
    if (exp.kind != wasm::ImportExportKind::kMemory || mem_done >= max_res ||
        exp.index >= ds.analysis.memories.size()) {
      continue;
    }
    ++mem_done;
    const wasm::MemoryInfo& mi = ds.analysis.memories[exp.index];
    std::string_view em_var = ds.b.FreshName("wem");
    out->push_back(mk::Const(t, em_var, OwnPropAccess(t, exp_a, exp.name)));
    if (first_exp_mem_expr_var.empty()) {
      first_exp_mem_expr_var = em_var;
    }
    EmitMemoryBufferLifecycle(ds, mk::Id(t, em_var), mi.is_memory64,
                              mi.is_shared, mi.has_maximum_pages, out);
  }

  // Exercise standalone memory32 and memory64 with resizable buffer views.
  const int mem_max_p = kLifecycleMemMaxPages.AsInt();
  std::string_view js_m32 = ds.b.FreshName("wm32");
  std::string_view js_m64 = ds.b.FreshName("wm64");
  out->push_back(mk::Let(t, js_m32, mk::Null(t)));
  Expression* m32_init = mk::New(
      t, mk::Member(t, mk::Id(t, "WebAssembly"), "Memory"),
      {mk::Object(t, {mk::Prop(t, "initial", mk::Num(t, 1)),
                      mk::Prop(t, "maximum",
                               mk::Num(t, static_cast<double>(mem_max_p)))})});
  out->push_back(GuardedTry(
      ds.b, {mk::ExprStmt(t, mk::Assign(t, mk::Id(t, js_m32), m32_init))}));
  std::vector<Statement*> m32_ops;
  EmitMemoryBufferLifecycle(ds, mk::Id(t, js_m32), /*is_64=*/false,
                            /*is_shared=*/false, /*has_max=*/true, &m32_ops);
  out->push_back(
      mk::If(t, mk::Id(t, js_m32), mk::Block(t, std::move(m32_ops))));
  out->push_back(mk::Let(t, js_m64, mk::Null(t)));
  out->push_back(GuardedTry(
      ds.b,
      {mk::ExprStmt(
          t, mk::Assign(
                 t, mk::Id(t, js_m64),
                 mk::New(
                     t, mk::Member(t, mk::Id(t, "WebAssembly"), "Memory"),
                     {mk::Object(
                         t, {mk::Prop(t, "initial", MakeU64BigInt(t, 1)),
                             mk::Prop(t, "maximum",
                                      MakeU64BigInt(
                                          t, static_cast<uint64_t>(mem_max_p))),
                             mk::Prop(t, "address", mk::Str(t, "i64"))})})))}));
  std::vector<Statement*> m64_ops;
  EmitMemoryBufferLifecycle(ds, mk::Id(t, js_m64), /*is_64=*/true,
                            /*is_shared=*/false, /*has_max=*/true, &m64_ops);
  out->push_back(
      mk::If(t, mk::Id(t, js_m64), mk::Block(t, std::move(m64_ops))));

  // Exercise ArrayBuffer transfer, transferToFixedLength, serializer and
  // detach.
  const int tbytes = kTransferBytes.AsInt();
  std::string_view ab_var = ds.b.FreshName("wab");
  std::string_view abv_var = ds.b.FreshName("wabv");
  std::string_view ab2_var = ds.b.FreshName("wab2");
  std::string_view ab3_var = ds.b.FreshName("wab3");
  std::string_view copy_src =
      !first_exp_mem_expr_var.empty() ? first_exp_mem_expr_var : js_m32;
  std::string_view src_view = ds.b.FreshName("wsv");
  std::vector<Statement*> ab_steps = {
      mk::Const(
          t, ab_var,
          mk::New(t, mk::Id(t, "ArrayBuffer"),
                  {mk::Num(t, static_cast<double>(tbytes)),
                   mk::Object(t, {mk::Prop(t, "maxByteLength",
                                           mk::Num(t, static_cast<double>(
                                                          tbytes * 2)))})})),
      mk::Const(t, abv_var,
                mk::New(t, mk::Id(t, "Uint8Array"), {mk::Id(t, ab_var)})),
      mk::If(
          t, mk::Id(t, copy_src),
          mk::Block(
              t,
              {mk::Const(
                   t, src_view,
                   mk::New(t, mk::Id(t, "Uint8Array"),
                           {mk::Member(t, mk::Id(t, copy_src), "buffer")})),
               mk::If(t,
                      mk::Binary(t, BinaryOp::kGreaterThan,
                                 mk::Member(t, mk::Id(t, src_view), "length"),
                                 mk::Num(t, 0)),
                      mk::Block(
                          t, {mk::ExprStmt(
                                 t, mk::Assign(t,
                                               mk::Index(t, mk::Id(t, abv_var),
                                                         mk::Num(t, 0)),
                                               mk::Index(t, mk::Id(t, src_view),
                                                         mk::Num(t, 0))))}))})),
      mk::Const(t, ab2_var,
                mk::CallMethod(t, mk::Id(t, ab_var), "transfer",
                               {mk::Num(t, static_cast<double>(tbytes * 2))})),
      mk::ExprStmt(t, mk::Member(t, mk::Id(t, ab_var), "detached")),
      mk::Const(
          t, ab3_var,
          mk::CallMethod(t, mk::Id(t, ab2_var), "transferToFixedLength", {})),
      mk::ExprStmt(t, mk::Member(t, mk::Id(t, ab2_var), "detached")),
      mk::If(
          t,
          BuildHasD8PropExpr(t, "serializer"),
          mk::Block(
              t,
              {GuardedTry(
                  ds.b,
                  {mk::ExprStmt(
                      t,
                      mk::CallMethod(
                          t, mk::Member(t, mk::Id(t, "d8"), "serializer"),
                          "deserialize",
                          {mk::CallMethod(
                              t, mk::Member(t, mk::Id(t, "d8"), "serializer"),
                              "serialize", {mk::Id(t, ab3_var)})}))})})),
      mk::If(
          t,
          mk::Binary(
              t, BinaryOp::kStrictEq,
              mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, "structuredClone")),
              mk::Str(t, "function")),
          mk::Block(
              t,
              {GuardedTry(
                  ds.b,
                  {mk::ExprStmt(
                      t,
                      mk::Call(
                          t, mk::Id(t, "structuredClone"),
                          {mk::Id(t, ab3_var),
                           mk::Object(
                               t, {mk::Prop(
                                      t, "transfer",
                                      mk::Array(
                                          t, {mk::Id(t, ab3_var)}))})}))})})),
  };
  if (ds.natives) {
    ab_steps.push_back(GuardedTry(
        ds.b,
        {mk::ExprStmt(t,
                      mk::Native(t, "ArrayBufferDetach", {mk::Id(t, ab3_var)})),
         mk::ExprStmt(t, mk::Member(t, mk::Id(t, ab3_var), "detached")),
         mk::If(t, mk::Id(t, js_m32),
                mk::Block(t, {mk::ExprStmt(
                                 t, mk::Native(t, "ArrayBufferDetach",
                                               {mk::Member(t, mk::Id(t, js_m32),
                                                           "buffer")}))}))}));
  }
  out->push_back(GuardedTry(ds.b, std::move(ab_steps)));

  // Pick a compatible function export from each instance for Table
  // operations.
  std::string_view fn_a_var;
  const wasm::FunctionSigInfo* sig_a = nullptr;
  std::string_view fn_b_var;
  for (size_t i = 0; i < funcs_a.size() && i < funcs_b.size(); ++i) {
    if (ds.IsCallableSignature(funcs_a[i].sig)) {
      fn_a_var = funcs_a[i].var_name;
      sig_a = &funcs_a[i].sig;
      fn_b_var = funcs_b[i].var_name;
      break;
    }
  }

  // Exercise exported tables, table32 and table64 with functions of `instB`.
  int tab_done = 0;
  for (const wasm::ExportInfo& exp : ds.analysis.exports) {
    if (exp.kind != wasm::ImportExportKind::kTable || tab_done >= max_res ||
        exp.index >= ds.analysis.tables.size()) {
      continue;
    }
    ++tab_done;
    const wasm::TableInfo& ti = ds.analysis.tables[exp.index];
    EmitTableCrossLifecycle(ds, OwnPropAccess(t, exp_a, exp.name),
                            ti.is_table64, fn_a_var, sig_a, fn_b_var, out);
  }
  EmitTableCrossLifecycle(
      ds,
      mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Table"),
              {mk::Object(t, {mk::Prop(t, "element", mk::Str(t, "anyfunc")),
                              mk::Prop(t, "initial", mk::Num(t, 1)),
                              mk::Prop(t, "maximum", mk::Num(t, 8))})}),
      /*is_table64=*/false, fn_a_var, sig_a, fn_b_var, out);
  EmitTableCrossLifecycle(
      ds,
      mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Table"),
              {mk::Object(t, {mk::Prop(t, "element", mk::Str(t, "anyfunc")),
                              mk::Prop(t, "initial", MakeU64BigInt(t, 1)),
                              mk::Prop(t, "maximum", MakeU64BigInt(t, 8)),
                              mk::Prop(t, "address", mk::Str(t, "i64"))})}),
      /*is_table64=*/true, fn_a_var, sig_a, fn_b_var, out);

  MaybeEmitJsApiProbes(ds, {}, out);

  // Call exported functions after table and memory mutations.
  if (sig_a != nullptr && !fn_a_var.empty()) {
    out->push_back(MakeCallFnStmt(ds, fn_a_var, *sig_a));
  }
  *detail = StringPrintf("WasmJsDrive memory-lifecycle (mem=%d tab=%d)",
                         mem_done, tab_done);
  return true;
}

// Mode 8: Module life cycle with pending async compile tier-up, many
// instances, dropping references, GC, code GC and re-instantiation.
bool EmitModuleLifecycleMode(DriveState& ds, const TargetBinding& binding,
                             const CompileOptionsInfo& compile_opts,
                             std::vector<Statement*>* out,
                             std::string* detail) {
  Tree* t = ds.tree();
  Random& r = ds.rng();

  BuiltImportObject built =
      BuildRuntimeImports(ds, compile_opts, ImportBuildOptions{});
  for (Statement* s : built.setup_stmts) {
    out->push_back(s);
  }

  std::vector<BoundFuncExport> funcs = CollectExportedFunctions(ds.analysis);
  const BoundFuncExport* primary =
      PickPreferredCallable(ds, funcs, /*prefer_import_reach=*/false,
                            /*prefer_throw_reach=*/false);

  // Start async compile first so tier-up runs while compilation is pending.
  std::string_view pend_var = ds.b.FreshName("wpend");
  std::vector<Expression*> comp_args = {mk::Id(t, binding.bytes_var)};
  if (Expression* o = BuildCompileOptionsExpr(t, compile_opts, false)) {
    comp_args.push_back(o);
  }
  std::string_view pm_param = ds.b.FreshName("pm");
  std::string_view pi_var = ds.b.FreshName("wpi");
  std::string_view pe_var = ds.b.FreshName("wpe");
  std::vector<Statement*> then_body = {
      mk::Const(
          t, pi_var,
          mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"),
                  {mk::Id(t, pm_param), mk::Id(t, built.import_obj_var)})),
      mk::Const(t, pe_var, mk::Member(t, mk::Id(t, pi_var), "exports")),
  };
  if (primary != nullptr) {
    std::string_view pf_var = ds.b.FreshName("wpf");
    then_body.push_back(
        mk::Const(t, pf_var, OwnPropAccess(t, pe_var, primary->export_name)));
    then_body.push_back(MakeCallFnStmt(ds, pf_var, primary->sig));
  }
  Expression* comp_p = mk::CallMethod(
      t,
      mk::CallMethod(
          t,
          mk::CallMethod(t, mk::Id(t, "WebAssembly"), "compile",
                         std::move(comp_args)),
          "then",
          {mk::Arrow(t, {pm_param}, {GuardedTry(ds.b, std::move(then_body))})}),
      "catch", {mk::Arrow(t, {}, {})});
  out->push_back(mk::Let(t, pend_var, mk::Null(t)));
  out->push_back(GuardedTry(
      ds.b, {mk::ExprStmt(t, mk::Assign(t, mk::Id(t, pend_var), comp_p))}));

  // Build and tier up many instances inside an isolated scope, then drop
  // refs.
  const int inst_count = kLifecycleInstances.AsInt();
  const int warmup = kLifecycleWarmupCalls.AsInt();
  std::vector<Statement*> scope_body;
  std::string_view lm_var = ds.b.FreshName("wlm");
  std::string_view insts_var = ds.b.FreshName("winsts");
  std::vector<Expression*> lm_args = {mk::Id(t, binding.bytes_var)};
  if (Expression* o = BuildCompileOptionsExpr(t, compile_opts, false)) {
    lm_args.push_back(o);
  }
  scope_body.push_back(
      mk::Let(t, lm_var,
              mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Module"),
                      std::move(lm_args))));
  scope_body.push_back(mk::Let(t, insts_var, mk::Array(t, {})));
  std::string_view li_idx = ds.b.FreshName("wk");
  std::string_view cur_inst = ds.b.FreshName("wci");
  std::vector<Statement*> loop_body = {
      mk::Const(t, cur_inst,
                mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"),
                        {mk::Id(t, lm_var), mk::Id(t, built.import_obj_var)})),
      mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, insts_var), "push",
                                     {mk::Id(t, cur_inst)})),
  };
  if (primary != nullptr) {
    std::string_view le_var = ds.b.FreshName("wle");
    std::string_view lf_var = ds.b.FreshName("wlf");
    loop_body.push_back(
        mk::Const(t, le_var, mk::Member(t, mk::Id(t, cur_inst), "exports")));
    loop_body.push_back(
        mk::Const(t, lf_var, OwnPropAccess(t, le_var, primary->export_name)));
    loop_body.push_back(IfFunctionGuard(
        t, lf_var,
        {mk::CountedLoop(
            t, ds.b.FreshName("ww"), mk::Num(t, static_cast<double>(warmup)),
            GuardedTry(ds.b,
                       {mk::ExprStmt(
                           t, mk::Call(t, mk::Id(t, lf_var),
                                       ds.MakeArgsForSig(primary->sig)))}))}));
    if (ds.natives && primary->is_defined) {
      loop_body.push_back(IfFunctionGuard(
          t, lf_var,
          {mk::ExprStmt(
              t, mk::Native(t, "WasmTierUpFunction", {mk::Id(t, lf_var)}))}));
    }
  }
  scope_body.push_back(
      mk::CountedLoop(t, li_idx, mk::Num(t, static_cast<double>(inst_count)),
                      mk::Block(t, std::move(loop_body))));
  scope_body.push_back(mk::ExprStmt(
      t, mk::Assign(t, mk::Member(t, mk::Id(t, insts_var), "length"),
                    mk::Num(t, 0))));
  scope_body.push_back(
      mk::ExprStmt(t, mk::Assign(t, mk::Id(t, insts_var), mk::Null(t))));
  scope_body.push_back(
      mk::ExprStmt(t, mk::Assign(t, mk::Id(t, lm_var), mk::Null(t))));

  out->push_back(GuardedTry(
      ds.b, {mk::ExprStmt(
                t, mk::Call(t, mk::Arrow(t, {}, std::move(scope_body)), {}))}));

  // Trigger GC and Wasm code GC before re-instantiating from bytes.
  out->push_back(MaybeGcStmt(ds.b));
  const bool do_code_gc = ds.natives && r.Chance(kLifecycleCodeGcChance());
  if (do_code_gc) {
    out->push_back(GuardedTry(
        ds.b, {mk::ExprStmt(t, mk::Native(t, "FlushLiftoffCode", {})),
               mk::ExprStmt(t, mk::Native(t, "WasmTriggerCodeGC", {}))}));
    out->push_back(MaybeGcStmt(ds.b));
  }

  std::string_view re_mod = ds.b.FreshName("wrm");
  std::string_view re_exp = ds.b.FreshName("wre");
  EmitFreshInstance(ds, binding.bytes_var, compile_opts, false,
                    built.import_obj_var, &re_mod, &re_exp, out);
  if (primary != nullptr) {
    std::string_view rf_var = ds.b.FreshName("wrf");
    out->push_back(
        mk::Const(t, rf_var, OwnPropAccess(t, re_exp, primary->export_name)));
    out->push_back(
        MakeCallFnStmt(ds, rf_var, primary->sig, /*prefer_alt=*/true));
  }

  *detail = StringPrintf("WasmJsDrive module-lifecycle (inst=%d code_gc=%d)",
                         inst_count, do_code_gc ? 1 : 0);
  return true;
}

}  // namespace wasm_js_drive
}  // namespace redline
