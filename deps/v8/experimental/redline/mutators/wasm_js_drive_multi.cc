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
using wasm_js_drive::MaybeEmitCodeLogging;
using wasm_js_drive::MaybeEmitJsApiProbes;
using wasm_js_drive::PickPreferredCallable;

REDLINE_TUNABLE(kMaxCustomSections, "mutators.WasmJsDrive.max_custom_sections",
                2, 0, 8, "maximum custom section names queried per step");
// Multi-instance, shared resource and GC-in-JS tunables.
REDLINE_TUNABLE(kReentrantChance, "mutators.WasmJsDrive.reentrant_chance", 0.75,
                0.0, 1.0,
                "probability that a JS import calls back into a Wasm export");
REDLINE_TUNABLE(kGcOpsChance, "mutators.WasmJsDrive.gc_ops_chance", 0.85, 0.0,
                1.0, "probability of JS operations on captured WasmGC objects");

// Compile paths and serialization tunables.
REDLINE_TUNABLE(kSerializeChance, "mutators.WasmJsDrive.serialize_chance", 0.75,
                0.0, 1.0,
                "probability of running d8 module serialize and deserialize");
REDLINE_TUNABLE(kAsyncChance, "mutators.WasmJsDrive.async_chance", 0.65, 0.0,
                1.0,
                "probability of running async validate/compile/instantiate");
REDLINE_TUNABLE(kStreamingChance, "mutators.WasmJsDrive.streaming_chance", 0.65,
                0.0, 1.0,
                "probability of running compileStreaming/instantiateStreaming");
REDLINE_TUNABLE(kExtraBuiltinsChance,
                "mutators.WasmJsDrive.extra_builtins_chance", 0.2, 0.0, 1.0,
                "probability of adding string-builtin options when optional");
REDLINE_TUNABLE(
    kSerializeEvictCacheChance,
    "mutators.WasmJsDrive.serialize_evict_cache_chance", 0.0, 0.0, 1.0,
    "probability to drop module references before d8.wasm.deserializeModule");
REDLINE_TUNABLE(
    kDeserializeMismatchChance,
    "mutators.WasmJsDrive.deserialize_mismatch_chance", 0.0, 0.0, 1.0,
    "probability to call d8.wasm.deserializeModule with mismatched bytes");
REDLINE_TUNABLE(kWellKnownConflictChance,
                "mutators.WasmJsDrive.well_known_conflict_chance", 0.0, 0.0,
                1.0,
                "probability of instantiating a second conflicting import "
                "object");
REDLINE_TUNABLE(kStreamingNegativeChance,
                "mutators.WasmJsDrive.streaming_negative_chance", 0.0, 0.0, 1.0,
                "probability of calling streaming APIs with truncated or bad "
                "bytes");

// JSPI tunables.
REDLINE_TUNABLE(kJspiMaxExports, "mutators.WasmJsDrive.max_jspi_exports", 2, 1,
                8, "maximum exports wrapped with WebAssembly.promising");
REDLINE_TUNABLE(kJspiAsyncImportChance,
                "mutators.WasmJsDrive.jspi_async_import_chance", 0.7, 0.0, 1.0,
                "probability of an async suspending import with await");
REDLINE_TUNABLE(kJspiTierUpChance, "mutators.WasmJsDrive.jspi_tier_up_chance",
                0.75, 0.0, 1.0,
                "probability of tiering up a promising export and recalling");
REDLINE_TUNABLE(
    kJspiDebugHookChance, "mutators.WasmJsDrive.jspi_debug_hook_chance", 0.0,
    0.0, 1.0, "probability to toggle d8.debugger around WebAssembly.promising");

}  // namespace

namespace wasm_js_drive {

// Mode 3: compile once, instantiate two instances sharing imported resources,
// run re-entrant JS imports, exercise exported memories/tables/globals/tags
// and operate on returned WasmGC objects from JS.
bool EmitMultiInstanceMode(DriveState& ds, const TargetBinding& binding,
                           const CompileOptionsInfo& compile_opts,
                           std::vector<Statement*>* out, std::string* detail) {
  Tree* t = ds.tree();
  Random& r = ds.rng();

  // Prepare re-entrant callback slot only when runtime function imports exist.
  const bool has_runtime_func_imports = std::ranges::any_of(
      ds.analysis.imports, [&](const wasm::ImportInfo& imp) {
        return imp.kind == wasm::ImportExportKind::kFunction &&
               !compile_opts.IsCompileTimeImport(imp, ds.analysis);
      });
  std::string_view reenter_var;
  std::string_view depth_var;
  const bool want_reentrant =
      has_runtime_func_imports && r.Chance(kReentrantChance());
  if (want_reentrant) {
    reenter_var = ds.b.FreshName("wre");
    depth_var = ds.b.FreshName("wdep");
    out->push_back(mk::Let(t, reenter_var, mk::Null(t)));
    out->push_back(mk::Let(t, depth_var, mk::Num(t, 0)));
  }

  ImportBuildOptions imp_opts;
  imp_opts.reentrant = want_reentrant;
  imp_opts.reenter_fn_var = reenter_var;
  imp_opts.depth_var = depth_var;
  imp_opts.gc_in_callback = r.Chance(GcChance());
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
  if (Expression* opts_expr = BuildCompileOptionsExpr(
          t, compile_opts, /*force_extra_builtins=*/false)) {
    mod_args.push_back(opts_expr);
  }
  std::string_view inst_a = ds.b.FreshName("winstA");
  std::string_view inst_b = ds.b.FreshName("winstB");
  out->push_back(mk::Let(t, inst_a, mk::Null(t)));
  out->push_back(GuardedTry(
      ds.b,
      {mk::ExprStmt(
           t, mk::Assign(
                  t, mk::Id(t, mod_var),
                  mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Module"),
                          std::move(mod_args)))),
       mk::ExprStmt(t, mk::CallMethod(
                           t, mk::Member(t, mk::Id(t, "WebAssembly"), "Module"),
                           "exports", {mk::Id(t, mod_var)})),
       mk::ExprStmt(t, mk::CallMethod(
                           t, mk::Member(t, mk::Id(t, "WebAssembly"), "Module"),
                           "imports", {mk::Id(t, mod_var)})),
       mk::ExprStmt(
           t,
           mk::Assign(
               t, mk::Id(t, inst_a),
               mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"),
                       {mk::Id(t, mod_var), mk::Id(t, built.import_obj_var)}))),
       mk::Const(
           t, inst_b,
           mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"),
                   {mk::Id(t, mod_var), mk::Id(t, built.import_obj_var)})),
       mk::ExprStmt(t, mk::Assign(t, mk::Id(t, exp_a),
                                  mk::Member(t, mk::Id(t, inst_a), "exports"))),
       mk::ExprStmt(t,
                    mk::Assign(t, mk::Id(t, exp_b),
                               mk::Member(t, mk::Id(t, inst_b), "exports")))}));

  if (has_runtime_func_imports && r.Chance(kWellKnownConflictChance())) {
    std::string_view alt_imp = ds.b.FreshName("walt");
    std::vector<Statement*> conflict_stmts = {
        mk::Const(t, alt_imp, MakeNullProtoObject(t)),
    };
    std::vector<std::string_view> done_mods;
    for (const wasm::ImportInfo& imp : ds.analysis.imports) {
      if (compile_opts.IsCompileTimeImport(imp, ds.analysis)) {
        continue;
      }
      if (std::ranges::find(done_mods, imp.module_name) == done_mods.end()) {
        done_mods.push_back(imp.module_name);
        Expression* orig_mod =
            OwnPropAccess(t, built.import_obj_var, imp.module_name);
        Expression* cloned_mod =
            mk::CallMethod(t, mk::Id(t, "Object"), "assign",
                           {MakeNullProtoObject(t), orig_mod});
        std::string_view sub_var = ds.b.FreshName("wmodalt");
        conflict_stmts.push_back(mk::Const(t, sub_var, cloned_mod));
        conflict_stmts.push_back(
            mk::ExprStmt(t, mk::Assign(t,
                                       mk::Index(t, mk::Id(t, alt_imp),
                                                 mk::Str(t, imp.module_name)),
                                       mk::Id(t, sub_var))));
      }
      if (imp.kind == wasm::ImportExportKind::kFunction) {
        Expression* slot = mk::Index(
            t, mk::Index(t, mk::Id(t, alt_imp), mk::Str(t, imp.module_name)),
            mk::Str(t, imp.field_name));
        Expression* conflict_fn =
            r.Coin()
                ? static_cast<Expression*>(mk::ArrowExpr(t, {}, mk::Num(t, 0)))
                : static_cast<Expression*>(
                      mk::Member(t, mk::Id(t, "Math"), "cos"));
        conflict_stmts.push_back(
            mk::ExprStmt(t, mk::Assign(t, slot, conflict_fn)));
      }
    }
    conflict_stmts.push_back(mk::ExprStmt(
        t, mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"),
                   {mk::Id(t, mod_var), mk::Id(t, alt_imp)})));
    out->push_back(GuardedTry(ds.b, std::move(conflict_stmts)));
  }

  CaptureExportedRefGlobals(ds, exp_a, out);

  // Bind exported functions of both instances.
  std::vector<BoundFuncExport> funcs_a = CollectExportedFunctions(ds.analysis);
  std::vector<BoundFuncExport> funcs_b = CollectExportedFunctions(ds.analysis);
  BindExportedFunctions(ds, exp_a, &funcs_a, out);
  for (BoundFuncExport& bf : funcs_b) {
    bf.var_name = ds.b.FreshName("wfb");
    out->push_back(
        mk::Const(t, bf.var_name, OwnPropAccess(t, exp_b, bf.export_name)));
  }

  // Wire the re-entrant callback to a zero-arg or simple export of `instB`.
  if (want_reentrant && !funcs_b.empty()) {
    size_t re_idx = 0;
    for (size_t i = 0; i < funcs_b.size(); ++i) {
      if (funcs_b[i].sig.params.empty() &&
          ds.IsCallableSignature(funcs_b[i].sig)) {
        re_idx = i;
        break;
      }
    }
    const BoundFuncExport& target = funcs_b[re_idx];
    if (ds.IsCallableSignature(target.sig)) {
      std::vector<Expression*> re_args = ds.MakeArgsForSig(target.sig);
      Expression* thunk = mk::Arrow(
          t, {},
          {mk::ExprStmt(
              t, mk::Call(t, mk::Id(t, target.var_name), std::move(re_args)))});
      out->push_back(IfFunctionGuard(
          t, target.var_name,
          {mk::ExprStmt(t, mk::Assign(t, mk::Id(t, reenter_var), thunk))}));
    }
  }

  // Drive exported memories, tables, globals and tags on `instA`.
  const int max_res = MaxResources();
  const int grow_delta = GrowDelta();
  int mem_done = 0;
  int tab_done = 0;
  int glob_done = 0;
  int tag_done = 0;
  std::string_view first_tag_var;

  for (const wasm::ExportInfo& exp : ds.analysis.exports) {
    switch (exp.kind) {
      case wasm::ImportExportKind::kMemory: {
        if (mem_done >= max_res || exp.index >= ds.analysis.memories.size()) {
          break;
        }
        ++mem_done;
        const wasm::MemoryInfo& mi = ds.analysis.memories[exp.index];
        std::string_view mvar = ds.b.FreshName("wmem");
        std::string_view vvar = ds.b.FreshName("wview");
        out->push_back(mk::Const(t, mvar, OwnPropAccess(t, exp_a, exp.name)));
        Expression* delta = MakeLimitValue(t, static_cast<uint64_t>(grow_delta),
                                           mi.is_memory64);
        std::vector<Statement*> mem_ops;
        mem_ops.push_back(mk::Const(
            t, vvar,
            mk::New(t, mk::Id(t, mi.is_shared ? "Int32Array" : "Uint8Array"),
                    {mk::Member(t, mk::Id(t, mvar), "buffer")})));
        Expression* non_empty =
            mk::Binary(t, BinaryOp::kGreaterThan,
                       mk::Member(t, mk::Id(t, vvar), "length"), mk::Num(t, 0));
        if (mi.is_shared) {
          mem_ops.push_back(mk::If(
              t, non_empty,
              mk::Block(
                  t,
                  {mk::ExprStmt(
                       t, mk::CallMethod(
                              t, mk::Id(t, "Atomics"), "add",
                              {mk::Id(t, vvar), mk::Num(t, 0), mk::Num(t, 1)})),
                   mk::ExprStmt(
                       t, mk::CallMethod(t, mk::Id(t, "Atomics"), "load",
                                         {mk::Id(t, vvar), mk::Num(t, 0)}))})));
          mem_ops.push_back(mk::ExprStmt(
              t, mk::CallMethod(t, mk::Id(t, mvar), "grow", {delta})));
        } else {
          mem_ops.push_back(mk::If(
              t, non_empty,
              mk::Block(
                  t, {mk::ExprStmt(
                         t, mk::Assign(
                                t, mk::Index(t, mk::Id(t, vvar), mk::Num(t, 0)),
                                mk::Num(t, 7)))})));
          mem_ops.push_back(GuardedTry(
              ds.b,
              {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, mvar),
                                              "toResizableBuffer", {})),
               mk::ExprStmt(
                   t, mk::CallMethod(t, mk::Id(t, mvar), "grow", {delta})),
               mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, mvar),
                                              "toFixedLengthBuffer", {}))}));
        }
        out->push_back(GuardedTry(ds.b, std::move(mem_ops)));
        break;
      }

      case wasm::ImportExportKind::kTable: {
        if (tab_done >= max_res || exp.index >= ds.analysis.tables.size()) {
          break;
        }
        ++tab_done;
        const wasm::TableInfo& ti = ds.analysis.tables[exp.index];
        std::string_view tvar = ds.b.FreshName("wtab");
        out->push_back(mk::Const(t, tvar, OwnPropAccess(t, exp_a, exp.name)));
        Expression* zero_idx = MakeLimitValue(t, 0, ti.is_table64);
        Expression* delta =
            MakeLimitValue(t, static_cast<uint64_t>(grow_delta), ti.is_table64);
        Expression* set_val = ds.MakeTypedArg(ti.element_type);
        std::vector<Statement*> tab_ops = {
            mk::ExprStmt(t, mk::Member(t, mk::Id(t, tvar), "length")),
            GuardedTry(
                ds.b, {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, tvar), "get",
                                                      {zero_idx}))}),
            GuardedTry(
                ds.b, {mk::ExprStmt(t, mk::CallMethod(
                                           t, mk::Id(t, tvar), "set",
                                           {MakeLimitValue(t, 0, ti.is_table64),
                                            set_val}))}),
            GuardedTry(ds.b,
                       {mk::ExprStmt(
                           t, mk::CallMethod(t, mk::Id(t, tvar), "grow",
                                             {delta, ds.MakeDefaultResult(
                                                         ti.element_type)}))}),
        };
        out->push_back(GuardedTry(ds.b, std::move(tab_ops)));
        break;
      }

      case wasm::ImportExportKind::kGlobal: {
        if (glob_done >= max_res || exp.index >= ds.analysis.globals.size()) {
          break;
        }
        ++glob_done;
        const wasm::GlobalInfo& gi = ds.analysis.globals[exp.index];
        if (!IsJsCompatibleValueType(gi.type, ds.analysis)) {
          break;
        }
        std::string_view gvar = ds.b.FreshName("wglob");
        out->push_back(mk::Const(t, gvar, OwnPropAccess(t, exp_a, exp.name)));
        std::vector<Statement*> gops = {
            mk::ExprStmt(t, mk::Member(t, mk::Id(t, gvar), "value")),
            mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, gvar), "valueOf", {})),
        };
        if (gi.mut) {
          gops.push_back(mk::ExprStmt(
              t, mk::Assign(t, mk::Member(t, mk::Id(t, gvar), "value"),
                            ds.MakeTypedArg(gi.type))));
        }
        out->push_back(GuardedTry(ds.b, std::move(gops)));
        break;
      }

      case wasm::ImportExportKind::kTag: {
        if (tag_done >= max_res || exp.index >= ds.analysis.tags.size()) {
          break;
        }
        ++tag_done;
        const wasm::TagInfo& tag = ds.analysis.tags[exp.index];
        std::string_view tgvar = ds.b.FreshName("wtag");
        out->push_back(mk::Const(t, tgvar, OwnPropAccess(t, exp_a, exp.name)));
        if (first_tag_var.empty()) {
          first_tag_var = tgvar;
        }
        std::vector<Expression*> payload;
        payload.reserve(tag.params.size());
        for (const wasm::ValueType& pt : tag.params) {
          payload.push_back(ds.MakeTypedArg(pt));
        }
        std::string_view ex_var = ds.b.FreshName("wexn");
        std::vector<Statement*> tops = {
            mk::Const(
                t, ex_var,
                mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Exception"),
                        {mk::Id(t, tgvar), mk::Array(t, std::move(payload))})),
            mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, ex_var), "is",
                                           {mk::Id(t, tgvar)})),
            mk::ExprStmt(t, mk::Member(t, mk::Id(t, ex_var), "stack")),
        };
        if (!tag.params.empty()) {
          tops.push_back(mk::ExprStmt(
              t, mk::CallMethod(t, mk::Id(t, ex_var), "getArg",
                                {mk::Id(t, tgvar), mk::Num(t, 0)})));
        }
        out->push_back(GuardedTry(ds.b, std::move(tops)));
        break;
      }

      case wasm::ImportExportKind::kFunction:
        break;
    }
  }

  // Also exercise shared imported resources when they were not exported.
  if (mem_done == 0 && !built.shared_memories.empty()) {
    const SharedResourceBinding& sm = built.shared_memories[0];
    if (sm.index < ds.analysis.memories.size()) {
      const wasm::MemoryInfo& mi = ds.analysis.memories[sm.index];
      Expression* delta =
          MakeLimitValue(t, static_cast<uint64_t>(grow_delta), mi.is_memory64);
      out->push_back(GuardedTry(
          ds.b,
          {mk::ExprStmt(t, mk::Member(t, mk::Id(t, sm.var_name), "buffer")),
           mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, sm.var_name), "grow",
                                          {delta}))}));
      ++mem_done;
    }
  }
  if (tab_done == 0 && !built.shared_tables.empty()) {
    const SharedResourceBinding& st = built.shared_tables[0];
    if (st.index < ds.analysis.tables.size()) {
      const wasm::TableInfo& ti = ds.analysis.tables[st.index];
      Expression* zero_idx = MakeLimitValue(t, 0, ti.is_table64);
      Expression* delta =
          MakeLimitValue(t, static_cast<uint64_t>(grow_delta), ti.is_table64);
      out->push_back(GuardedTry(
          ds.b,
          {mk::ExprStmt(t, mk::Member(t, mk::Id(t, st.var_name), "length")),
           GuardedTry(ds.b,
                      {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, st.var_name),
                                                      "get", {zero_idx}))}),
           GuardedTry(ds.b, {mk::ExprStmt(
                                t, mk::CallMethod(
                                       t, mk::Id(t, st.var_name), "set",
                                       {MakeLimitValue(t, 0, ti.is_table64),
                                        ds.MakeTypedArg(ti.element_type)}))}),
           GuardedTry(
               ds.b, {mk::ExprStmt(
                         t, mk::CallMethod(t, mk::Id(t, st.var_name), "grow",
                                           {delta, ds.MakeDefaultResult(
                                                       ti.element_type)}))})}));
      ++tab_done;
    }
  }
  if (glob_done == 0 && !built.shared_globals.empty()) {
    const SharedResourceBinding& sg = built.shared_globals[0];
    if (sg.index < ds.analysis.globals.size()) {
      const wasm::GlobalInfo& gi = ds.analysis.globals[sg.index];
      if (IsJsCompatibleValueType(gi.type, ds.analysis)) {
        std::vector<Statement*> gops = {
            mk::ExprStmt(t, mk::Member(t, mk::Id(t, sg.var_name), "value")),
            mk::ExprStmt(
                t, mk::CallMethod(t, mk::Id(t, sg.var_name), "valueOf", {})),
        };
        if (gi.mut) {
          gops.push_back(mk::ExprStmt(
              t, mk::Assign(t, mk::Member(t, mk::Id(t, sg.var_name), "value"),
                            ds.MakeTypedArg(gi.type))));
        }
        out->push_back(GuardedTry(ds.b, std::move(gops)));
        ++glob_done;
      }
    }
  }
  if (first_tag_var.empty() && !built.shared_tags.empty()) {
    first_tag_var = built.shared_tags[0].var_name;
  }

  // Order producers first so captured WasmGC results feed into consumer calls
  // across both instances.
  std::vector<size_t> call_order;
  call_order.reserve(funcs_a.size());
  for (size_t i = 0; i < funcs_a.size(); ++i) {
    if (FindFirstRefResult(funcs_a[i].sig, ds.analysis) != SIZE_MAX) {
      call_order.push_back(i);
    }
  }
  for (size_t i = 0; i < funcs_a.size(); ++i) {
    if (FindFirstRefResult(funcs_a[i].sig, ds.analysis) == SIZE_MAX) {
      call_order.push_back(i);
    }
  }

  // Invoke exports on both `instA` and `instB`, capturing GC results and
  // inspecting any thrown `WebAssembly.Exception`.
  const int max_exp = MaxExports();
  int called = 0;
  for (size_t i : call_order) {
    if (called >= max_exp) {
      break;
    }
    const BoundFuncExport& fa = funcs_a[i];
    const BoundFuncExport& fb = funcs_b[i];
    if (!ds.IsCallableSignature(fa.sig)) {
      continue;
    }
    ++called;

    const size_t ref_res_idx = FindFirstRefResult(fa.sig, ds.analysis);
    std::string_view cap_var;
    if (ref_res_idx != SIZE_MAX) {
      cap_var = ds.b.FreshName("wgc");
      out->push_back(mk::Let(t, cap_var, mk::Null(t)));
    }

    auto emit_call = [&](std::string_view fn_name, bool capture) -> Statement* {
      Expression* call =
          mk::Call(t, mk::Id(t, fn_name), ds.MakeArgsForSig(fa.sig));
      std::vector<Statement*> try_body;
      if (capture && !cap_var.empty()) {
        if (fa.sig.results.size() == 1) {
          try_body.push_back(
              mk::ExprStmt(t, mk::Assign(t, mk::Id(t, cap_var), call)));
        } else {
          std::string_view res_var = ds.b.FreshName("wres");
          try_body.push_back(mk::Const(t, res_var, call));
          try_body.push_back(mk::ExprStmt(
              t, mk::Assign(
                     t, mk::Id(t, cap_var),
                     mk::Index(t, mk::Id(t, res_var),
                               mk::Num(t, static_cast<double>(ref_res_idx))))));
        }
      } else {
        try_body.push_back(mk::ExprStmt(t, call));
      }
      if (!first_tag_var.empty()) {
        std::string_view ex = ds.b.FreshName("ex");
        return mk::Try(
            t, std::move(try_body), ex,
            {BuildInspectWasmExceptionStmt(ds, ex, first_tag_var, inst_a)});
      }
      return GuardedTry(ds.b, std::move(try_body));
    };

    out->push_back(
        IfFunctionGuard(t, fa.var_name, {emit_call(fa.var_name, true)}));
    out->push_back(
        IfFunctionGuard(t, fb.var_name, {emit_call(fb.var_name, false)}));
    if (!cap_var.empty()) {
      ds.gc_refs.push_back(CapturedRef{cap_var, fa.sig.results[ref_res_idx]});
    }
  }

  if (r.Chance(kGcOpsChance())) {
    EmitGcObjectJsOps(ds, out);
  }
  MaybeEmitJsApiProbes(ds, first_tag_var, out);
  if (r.Chance(GcChance())) {
    out->push_back(MaybeGcStmt(ds.b));
  }

  *detail = StringPrintf(
      "WasmJsDrive multi-instance (funcs=%d mem=%d tab=%d glob=%d tag=%d)",
      called, mem_done, tab_done, glob_done, tag_done);
  return true;
}

// Mode 4: sync/async/streaming compile paths, `Module.{exports,imports,
// customSections}` and `d8.wasm.serializeModule`/`deserializeModule`.
bool EmitCompilePathsMode(DriveState& ds, const TargetBinding& binding,
                          const CompileOptionsInfo& compile_opts,
                          std::vector<Statement*>* out, std::string* detail) {
  Tree* t = ds.tree();
  Random& r = ds.rng();
  MaybeEmitCodeLogging(ds, out);

  const bool force_extra_builtins =
      !compile_opts.AnyRequired() && r.Chance(kExtraBuiltinsChance());
  auto make_opts = [&]() -> Expression* {
    return BuildCompileOptionsExpr(t, compile_opts, force_extra_builtins);
  };

  BuiltImportObject built =
      BuildRuntimeImports(ds, compile_opts, ImportBuildOptions{});
  for (Statement* s : built.setup_stmts) {
    out->push_back(s);
  }

  std::vector<BoundFuncExport> funcs = CollectExportedFunctions(ds.analysis);
  const BoundFuncExport* first_callable = nullptr;
  for (const BoundFuncExport& bf : funcs) {
    if (ds.IsCallableSignature(bf.sig)) {
      first_callable = &bf;
      break;
    }
  }

  auto make_export_call_stmt = [&](std::string_view exp_obj) -> Statement* {
    if (first_callable == nullptr) {
      return mk::Empty(t);
    }
    std::string_view fn_var = ds.b.FreshName("wcf");
    std::vector<Expression*> args = ds.MakeArgsForSig(first_callable->sig);
    return mk::Block(
        t, {mk::Const(t, fn_var,
                      OwnPropAccess(t, exp_obj, first_callable->export_name)),
            IfFunctionGuard(
                t, fn_var,
                {GuardedTry(ds.b,
                            {mk::ExprStmt(t, mk::Call(t, mk::Id(t, fn_var),
                                                      std::move(args)))})})});
  };

  bool did_serialize = false;
  bool did_async = false;
  bool did_streaming = false;

  // Always run at least one compile path.
  const bool want_ser = r.Chance(kSerializeChance());
  const bool want_async = r.Chance(kAsyncChance());
  const bool want_stream =
      r.Chance(kStreamingChance()) || (!want_ser && !want_async);
  const bool evict_cache = want_ser && kSerializeEvictCacheChance() > 0.0 &&
                           r.Chance(kSerializeEvictCacheChance());
  const bool test_mismatch = want_ser && kDeserializeMismatchChance() > 0.0 &&
                             r.Chance(kDeserializeMismatchChance());

  // Sync compile + Module inspection + d8 serialize/deserialize.
  {
    std::string_view mod_var = ds.b.FreshName("wmod");
    std::string_view inst_var = ds.b.FreshName("winst");
    std::vector<Expression*> mod_args = {mk::Id(t, binding.bytes_var)};
    if (Expression* o = make_opts()) {
      mod_args.push_back(o);
    }
    std::vector<Statement*> sync_body;
    sync_body.push_back(
        mk::Const(t, mod_var,
                  mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Module"),
                          std::move(mod_args))));
    sync_body.push_back(mk::ExprStmt(
        t, mk::CallMethod(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Module"),
                          "exports", {mk::Id(t, mod_var)})));
    sync_body.push_back(mk::ExprStmt(
        t, mk::CallMethod(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Module"),
                          "imports", {mk::Id(t, mod_var)})));

    const int max_cs = kMaxCustomSections.AsInt();
    int cs_count = 0;
    for (const std::string& cs_name : ds.analysis.custom_section_names) {
      if (cs_count >= max_cs) {
        break;
      }
      sync_body.push_back(mk::ExprStmt(
          t, mk::CallMethod(
                 t, mk::Member(t, mk::Id(t, "WebAssembly"), "Module"),
                 "customSections", {mk::Id(t, mod_var), mk::Str(t, cs_name)})));
      ++cs_count;
    }
    if (cs_count == 0 && max_cs > 0) {
      sync_body.push_back(mk::ExprStmt(
          t, mk::CallMethod(
                 t, mk::Member(t, mk::Id(t, "WebAssembly"), "Module"),
                 "customSections", {mk::Id(t, mod_var), mk::Str(t, "name")})));
    }

    if (want_ser) {
      did_serialize = true;
      sync_body.push_back(mk::Const(
          t, inst_var,
          mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"),
                  {mk::Id(t, mod_var), mk::Id(t, built.import_obj_var)})));
      if (first_callable != nullptr) {
        std::string_view sexp_var = ds.b.FreshName("wsexp");
        std::string_view fn_var = ds.b.FreshName("wsf");
        sync_body.push_back(mk::Const(
            t, sexp_var, mk::Member(t, mk::Id(t, inst_var), "exports")));
        sync_body.push_back(
            mk::Const(t, fn_var,
                      OwnPropAccess(t, sexp_var, first_callable->export_name)));
        std::vector<Statement*> warm;
        warm.push_back(GuardedTry(
            ds.b, {mk::ExprStmt(
                      t, mk::Call(t, mk::Id(t, fn_var),
                                  ds.MakeArgsForSig(first_callable->sig)))}));
        if (ds.natives && first_callable->is_defined) {
          warm.push_back(mk::ExprStmt(
              t, mk::Native(t, "WasmTierUpFunction", {mk::Id(t, fn_var)})));
        }
        sync_body.push_back(IfFunctionGuard(t, fn_var, std::move(warm)));
      }

      auto build_deser_steps = [&](std::string_view ser_var) {
        std::string_view dmod_var = ds.b.FreshName("wdmod");
        std::string_view dinst_var = ds.b.FreshName("wdinst");
        std::string_view dexp_var = ds.b.FreshName("wdexp");
        std::vector<Expression*> deser_args = {mk::Id(t, ser_var),
                                               mk::Id(t, binding.bytes_var)};
        if (Expression* o = make_opts()) {
          deser_args.push_back(o);
        }
        std::vector<Statement*> steps;
        steps.push_back(mk::Const(
            t, dmod_var,
            mk::CallMethod(t, mk::Member(t, mk::Id(t, "d8"), "wasm"),
                           "deserializeModule", std::move(deser_args))));
        if (test_mismatch) {
          // Probe deserializeModule with minimal valid mismatch bytes.
          Expression* mismatch_bytes = mk::New(
              t, mk::Id(t, "Uint8Array"),
              {mk::Array(t, {mk::Num(t, 0), mk::Num(t, 97), mk::Num(t, 115),
                             mk::Num(t, 109), mk::Num(t, 1), mk::Num(t, 0),
                             mk::Num(t, 0), mk::Num(t, 0)})});
          steps.push_back(GuardedTry(
              ds.b,
              {mk::ExprStmt(
                  t, mk::CallMethod(t, mk::Member(t, mk::Id(t, "d8"), "wasm"),
                                    "deserializeModule",
                                    {mk::Id(t, ser_var), mismatch_bytes}))}));
        }
        steps.push_back(mk::Const(
            t, dinst_var,
            mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"),
                    {mk::Id(t, dmod_var), mk::Id(t, built.import_obj_var)})));
        steps.push_back(mk::Const(
            t, dexp_var, mk::Member(t, mk::Id(t, dinst_var), "exports")));
        if (first_callable != nullptr) {
          steps.push_back(make_export_call_stmt(dexp_var));
        }
        return steps;
      };

      Expression* has_d8_wasm = BuildHasD8PropExpr(t, "wasm");
      std::string_view ser_var = ds.b.FreshName("wser");
      if (evict_cache) {
        // Scope source module references inside an arrow call so GC evicts
        // the native module cache before deserializeModule runs.
        sync_body.push_back(mk::If(
            t, has_d8_wasm,
            mk::Return(
                t, mk::CallMethod(t, mk::Member(t, mk::Id(t, "d8"), "wasm"),
                                  "serializeModule", {mk::Id(t, mod_var)}))));
        sync_body.push_back(mk::Return(t, mk::Null(t)));
        std::vector<Statement*> evicted_seq = {
            mk::Const(t, ser_var,
                      mk::Call(t, mk::Arrow(t, {}, std::move(sync_body)), {})),
            MaybeGcStmt(ds.b),
            MaybeGcStmt(ds.b),
            mk::If(
                t,
                mk::Logical(t, fast::LogicalOp::kAnd,
                            BuildHasD8PropExpr(t, "wasm"), mk::Id(t, ser_var)),
                mk::Block(t, build_deser_steps(ser_var))),
        };
        out->push_back(GuardedTry(ds.b, std::move(evicted_seq)));
      } else {
        std::vector<Statement*> ser_steps = {
            mk::Const(t, ser_var,
                      mk::CallMethod(t, mk::Member(t, mk::Id(t, "d8"), "wasm"),
                                     "serializeModule", {mk::Id(t, mod_var)})),
        };
        if (r.Chance(GcChance())) {
          ser_steps.push_back(MaybeGcStmt(ds.b));
        }
        for (Statement* s : build_deser_steps(ser_var)) {
          ser_steps.push_back(s);
        }
        sync_body.push_back(
            mk::If(t, has_d8_wasm, mk::Block(t, std::move(ser_steps))));
        out->push_back(GuardedTry(ds.b, std::move(sync_body)));
      }
    } else {
      out->push_back(GuardedTry(ds.b, std::move(sync_body)));
    }
  }

  // Async `WebAssembly.validate`, `compile`, and `instantiate`.
  if (want_async) {
    did_async = true;
    std::vector<Expression*> val_args = {mk::Id(t, binding.bytes_var)};
    std::vector<Expression*> comp_args = {mk::Id(t, binding.bytes_var)};
    std::vector<Expression*> inst_args = {mk::Id(t, binding.bytes_var),
                                          mk::Id(t, built.import_obj_var)};
    if (Expression* o = make_opts()) {
      val_args.push_back(o);
    }
    if (Expression* o = make_opts()) {
      comp_args.push_back(o);
    }
    if (Expression* o = make_opts()) {
      inst_args.push_back(o);
    }

    std::string_view m_param = ds.b.FreshName("m");
    std::string_view r_param = ds.b.FreshName("res");
    std::string_view ai_var = ds.b.FreshName("wi");
    std::string_view ae_var = ds.b.FreshName("we");
    std::vector<Statement*> comp_then = {
        mk::Const(
            t, ai_var,
            mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"),
                    {mk::Id(t, m_param), mk::Id(t, built.import_obj_var)})),
        mk::Const(t, ae_var, mk::Member(t, mk::Id(t, ai_var), "exports")),
    };
    if (first_callable != nullptr) {
      comp_then.push_back(make_export_call_stmt(ae_var));
    }

    std::string_view ie_var = ds.b.FreshName("we");
    std::vector<Statement*> inst_then = {
        mk::Const(t, ie_var,
                  mk::Member(t, mk::Member(t, mk::Id(t, r_param), "instance"),
                             "exports")),
    };
    if (first_callable != nullptr) {
      inst_then.push_back(make_export_call_stmt(ie_var));
    }

    Expression* comp_p = mk::CallMethod(
        t,
        mk::CallMethod(t,
                       mk::CallMethod(t, mk::Id(t, "WebAssembly"), "compile",
                                      std::move(comp_args)),
                       "then", {mk::Arrow(t, {m_param}, std::move(comp_then))}),
        "catch", {mk::Arrow(t, {}, {})});
    Expression* inst_p = mk::CallMethod(
        t,
        mk::CallMethod(t,
                       mk::CallMethod(t, mk::Id(t, "WebAssembly"),
                                      "instantiate", std::move(inst_args)),
                       "then", {mk::Arrow(t, {r_param}, std::move(inst_then))}),
        "catch", {mk::Arrow(t, {}, {})});
    out->push_back(GuardedTry(
        ds.b, {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, "WebAssembly"),
                                              "validate", std::move(val_args))),
               mk::ExprStmt(t, comp_p), mk::ExprStmt(t, inst_p)}));
  }

  // Streaming compileStreaming / instantiateStreaming (enabled by
  // `--wasm-test-streaming` in d8).
  if (want_stream) {
    did_streaming = true;
    std::vector<Expression*> cs_args = {
        mk::CallMethod(t, mk::Id(t, "Promise"), "resolve",
                       {mk::Id(t, binding.bytes_var)}),
    };
    std::vector<Expression*> is_args = {
        mk::Id(t, binding.bytes_var),
        mk::Id(t, built.import_obj_var),
    };
    if (Expression* o = make_opts()) {
      cs_args.push_back(o);
    }
    if (Expression* o = make_opts()) {
      is_args.push_back(o);
    }

    std::string_view sm_param = ds.b.FreshName("sm");
    std::string_view sr_param = ds.b.FreshName("sr");
    std::string_view se_var = ds.b.FreshName("wse");
    std::vector<Statement*> is_then = {
        mk::Const(t, se_var,
                  mk::Member(t, mk::Member(t, mk::Id(t, sr_param), "instance"),
                             "exports")),
    };
    if (first_callable != nullptr) {
      is_then.push_back(make_export_call_stmt(se_var));
    }

    Expression* cs_p = mk::CallMethod(
        t,
        mk::CallMethod(
            t,
            mk::CallMethod(t, mk::Id(t, "WebAssembly"), "compileStreaming",
                           std::move(cs_args)),
            "then",
            {mk::Arrow(
                t, {sm_param},
                {mk::ExprStmt(
                    t, mk::CallMethod(
                           t, mk::Member(t, mk::Id(t, "WebAssembly"), "Module"),
                           "exports", {mk::Id(t, sm_param)}))})}),
        "catch", {mk::Arrow(t, {}, {})});
    Expression* is_p = mk::CallMethod(
        t,
        mk::CallMethod(
            t,
            mk::CallMethod(t, mk::Id(t, "WebAssembly"), "instantiateStreaming",
                           std::move(is_args)),
            "then", {mk::Arrow(t, {sr_param}, std::move(is_then))}),
        "catch", {mk::Arrow(t, {}, {})});
    out->push_back(
        GuardedTry(ds.b, {mk::ExprStmt(t, cs_p), mk::ExprStmt(t, is_p)}));

    if (r.Chance(kStreamingNegativeChance())) {
      auto caught_stream = [&](Expression* val_expr,
                               bool use_inst) -> Statement* {
        Expression* resolved =
            mk::CallMethod(t, mk::Id(t, "Promise"), "resolve", {val_expr});
        const char* method =
            use_inst ? "instantiateStreaming" : "compileStreaming";
        Expression* call =
            mk::CallMethod(t, mk::Id(t, "WebAssembly"), method, {resolved});
        return mk::ExprStmt(
            t, mk::CallMethod(t, call, "catch", {mk::Arrow(t, {}, {})}));
      };
      Expression* empty_buf =
          mk::New(t, mk::Id(t, "Uint8Array"), {mk::Num(t, 0)});
      Expression* trunc_hdr =
          mk::CallMethod(t, mk::Id(t, binding.bytes_var), "subarray",
                         {mk::Num(t, 0), mk::Num(t, 7)});
      Expression* len_minus1 = mk::Binary(
          t, BinaryOp::kSub,
          mk::Member(t, mk::Id(t, binding.bytes_var), "length"), mk::Num(t, 1));
      Expression* trunc_sec =
          mk::CallMethod(t, mk::Id(t, binding.bytes_var), "subarray",
                         {mk::Num(t, 0), len_minus1});
      out->push_back(GuardedTry(
          ds.b,
          {caught_stream(empty_buf, false), caught_stream(trunc_hdr, false),
           caught_stream(trunc_sec, false), caught_stream(mk::Null(t), true)}));
    }
  }

  if (r.Chance(GcChance())) {
    out->push_back(MaybeGcStmt(ds.b));
  }

  *detail = StringPrintf(
      "WasmJsDrive compile-paths (ser=%d async=%d stream=%d)",
      did_serialize ? 1 : 0, did_async ? 1 : 0, did_streaming ? 1 : 0);
  return true;
}

// Mode 5: JavaScript Promise Integration (`WebAssembly.Suspending` imports and
// `WebAssembly.promising` export wrappers).
bool EmitJspiMode(DriveState& ds, const TargetBinding& binding,
                  const CompileOptionsInfo& compile_opts,
                  std::vector<Statement*>* out, std::string* detail) {
  Tree* t = ds.tree();
  Random& r = ds.rng();

  ImportBuildOptions imp_opts;
  imp_opts.suspending = true;
  imp_opts.jspi_async_import_chance = kJspiAsyncImportChance();
  imp_opts.gc_in_callback = r.Chance(GcChance());
  BuiltImportObject built = BuildRuntimeImports(ds, compile_opts, imp_opts);
  for (Statement* s : built.setup_stmts) {
    out->push_back(s);
  }

  std::string_view mod_var;
  std::string_view exports_var;
  EmitFreshInstance(ds, binding.bytes_var, compile_opts, false,
                    built.import_obj_var, &mod_var, &exports_var, out);
  CaptureExportedRefGlobals(ds, exports_var, out);

  std::vector<BoundFuncExport> funcs = CollectExportedFunctions(ds.analysis);
  if (funcs.empty()) {
    return false;
  }
  BindExportedFunctions(ds, exports_var, &funcs, out);

  const int max_jspi = kJspiMaxExports.AsInt();
  const bool use_dbg_hook =
      kJspiDebugHookChance() > 0.0 && r.Chance(kJspiDebugHookChance());
  int wrapped = 0;
  std::vector<Statement*> jspi_calls;
  for (const BoundFuncExport& bf : funcs) {
    if (wrapped >= max_jspi) {
      break;
    }
    if (!ds.IsCallableSignature(bf.sig)) {
      continue;
    }
    ++wrapped;
    std::string_view prom_var = ds.b.FreshName("wpf");
    std::vector<Statement*> steps;
    steps.push_back(
        mk::Const(t, prom_var,
                  mk::CallMethod(t, mk::Id(t, "WebAssembly"), "promising",
                                 {mk::Id(t, bf.var_name)})));
    auto emit_prom_call = [&](bool alt) -> Statement* {
      Expression* call =
          mk::Call(t, mk::Id(t, prom_var), ds.MakeArgsForSig(bf.sig, alt));
      Expression* caught =
          mk::CallMethod(t, call, "catch", {mk::Arrow(t, {}, {})});
      return GuardedTry(ds.b, {mk::ExprStmt(t, caught)});
    };
    steps.push_back(emit_prom_call(false));
    if (ds.natives && bf.is_defined && r.Chance(kJspiTierUpChance())) {
      steps.push_back(mk::ExprStmt(
          t, mk::Native(t, "WasmTierUpFunction", {mk::Id(t, bf.var_name)})));
      steps.push_back(emit_prom_call(true));
    }
    jspi_calls.push_back(
        IfFunctionGuard(t, bf.var_name, {GuardedTry(ds.b, std::move(steps))}));
  }

  if (wrapped == 0) {
    return false;
  }
  if (use_dbg_hook) {
    // Enable d8.debugger around promising calls so suspension hits promise
    // hooks.
    std::string_view dbg_flag = ds.b.FreshName("wdbg");
    out->push_back(mk::Let(t, dbg_flag, mk::Bool(t, false)));
    out->push_back(mk::If(
        t, BuildHasD8PropExpr(t, "debugger"),
        mk::Block(
            t,
            {GuardedTry(
                ds.b, {mk::ExprStmt(
                           t, mk::CallMethod(
                                  t, mk::Member(t, mk::Id(t, "d8"), "debugger"),
                                  "enable", {})),
                       mk::ExprStmt(t, mk::Assign(t, mk::Id(t, dbg_flag),
                                                  mk::Bool(t, true)))})})));
    std::vector<Statement*> dbg_fin = {
        mk::If(
            t, mk::Id(t, dbg_flag),
            mk::Block(
                t, {GuardedTry(
                       ds.b,
                       {mk::ExprStmt(
                           t, mk::CallMethod(
                                  t, mk::Member(t, mk::Id(t, "d8"), "debugger"),
                                  "disable", {}))})})),
    };
    out->push_back(
        mk::Try(t, std::move(jspi_calls), ds.b.FreshName("e"), {}, &dbg_fin));
  } else {
    for (Statement* s : jspi_calls) {
      out->push_back(s);
    }
  }
  if (r.Chance(GcChance())) {
    out->push_back(MaybeGcStmt(ds.b));
  }
  *detail = StringPrintf("WasmJsDrive jspi (%d export(s))", wrapped);
  return true;
}

}  // namespace wasm_js_drive
}  // namespace redline
