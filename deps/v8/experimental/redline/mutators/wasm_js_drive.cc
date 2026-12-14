// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/mutators/wasm_js_drive.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/mutators/wasm_drive_helpers.h"
#include "experimental/redline/mutators/wasm_js_drive_internal.h"
#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/values.h"

namespace redline {

namespace {

using fast::BinaryOp;
using fast::Expression;
using fast::Node;
using fast::Statement;
using fast::Tree;
using fast::UnaryOp;
using fast::WasmBytesLiteral;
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
using wasm_drive::MakeNum;
using wasm_drive::OwnPropAccess;
using wasm_drive::ResolveTargetBinding;
using wasm_drive::RuntimeImportOptions;
using wasm_drive::TargetBinding;
using wasm_drive::WasmProgramLimits;

constexpr size_t kNumDriveModes = 12;

// Mode weights.
REDLINE_TUNABLE(kOptCallerWeight, "mutators.WasmJsDrive.opt_caller_weight", 1.0,
                0.0, 100.0,
                "weight of the Maglev and TurboFan JS caller drive mode");
REDLINE_TUNABLE(kTierDriveWeight, "mutators.WasmJsDrive.tier_drive_weight", 1.0,
                0.0, 100.0,
                "weight of the multi-call tiering and deopt drive mode");
REDLINE_TUNABLE(kMultiInstanceWeight,
                "mutators.WasmJsDrive.multi_instance_weight", 1.0, 0.0, 100.0,
                "weight of the multi-instance, resource and GC-in-JS mode");
REDLINE_TUNABLE(kCompilePathsWeight,
                "mutators.WasmJsDrive.compile_paths_weight", 1.0, 0.0, 100.0,
                "weight of the compile, streaming and serialization mode");
REDLINE_TUNABLE(kJspiWeight, "mutators.WasmJsDrive.jspi_weight", 1.0, 0.0,
                100.0, "weight of the WebAssembly JSPI stack-switching mode");
REDLINE_TUNABLE(kWorkerThreadsWeight,
                "mutators.WasmJsDrive.worker_threads_weight", 0.0, 0.0, 100.0,
                "weight of the Worker threads and shared memory mode");
REDLINE_TUNABLE(kMemoryLifecycleWeight,
                "mutators.WasmJsDrive.memory_lifecycle_weight", 0.0, 0.0, 100.0,
                "weight of the memory, buffer and table life-cycle mode");
REDLINE_TUNABLE(kModuleLifecycleWeight,
                "mutators.WasmJsDrive.module_lifecycle_weight", 1.0, 0.0, 100.0,
                "weight of the module GC, code GC and async-tiering mode");
REDLINE_TUNABLE(kExceptionsStacksWeight,
                "mutators.WasmJsDrive.exceptions_stacks_weight", 0.0, 0.0,
                100.0,
                "weight of the exceptions, stack trace and overflow mode");
REDLINE_TUNABLE(kDebuggerProfilerWeight,
                "mutators.WasmJsDrive.debugger_profiler_weight", 0.0, 0.0,
                100.0, "weight of the d8 debugger, REPL and profiler mode");
REDLINE_TUNABLE(kJsInlineWeight, "mutators.WasmJsDrive.js_inline_weight", 0.0,
                0.0, 100.0,
                "weight of the JS-to-Wasm and Wasm-to-JS inlining mode");
REDLINE_TUNABLE(
    kCrossLinkWeight, "mutators.WasmJsDrive.cross_link_weight", 0.0, 0.0, 100.0,
    "weight of the cross-module Wasm and JS import-link drive mode");

// General drive bounds and value synthesis tunables.
REDLINE_TUNABLE(kMaxExports, "mutators.WasmJsDrive.max_exports", 6, 1, 16,
                "maximum exported functions driven per mutation");
REDLINE_TUNABLE(kMaxResources, "mutators.WasmJsDrive.max_resources", 4, 1, 16,
                "maximum exported memories, tables, globals or tags driven");
REDLINE_TUNABLE(kMaxConstructedMemoryPages,
                "mutators.WasmJsDrive.max_memory_pages", 256, 1, 4096,
                "maximum initial or maximum page count for imported memories");
REDLINE_TUNABLE(kMaxConstructedTableSize, "mutators.WasmJsDrive.max_table_size",
                1024, 1, 16384,
                "maximum initial or maximum slot count for imported tables");
REDLINE_TUNABLE(kMaxInlineCloneBytes,
                "mutators.WasmJsDrive.max_inline_clone_bytes", 16384, 64,
                131072, "maximum byte size cloned for inline module literals");
REDLINE_TUNABLE(kGcChance, "mutators.WasmJsDrive.gc_chance", 0.35, 0.0, 1.0,
                "probability of emitting a gc() call between drive steps");
REDLINE_TUNABLE(kEdgeArgChance, "mutators.WasmJsDrive.edge_arg_chance", 0.35,
                0.0, 1.0, "probability of picking an edge numeric argument");
REDLINE_TUNABLE(kArgRange, "mutators.WasmJsDrive.arg_range", 64, 1, 10000,
                "magnitude limit for random numeric export arguments");
REDLINE_TUNABLE(kNullRefChance, "mutators.WasmJsDrive.null_ref_chance", 0.3,
                0.0, 1.0, "probability of passing null for a nullable ref");
REDLINE_TUNABLE(kGcReuseChance, "mutators.WasmJsDrive.gc_reuse_chance", 0.7,
                0.0, 1.0, "probability of passing a captured WasmGC value");
REDLINE_TUNABLE(kMaxProgramModules, "mutators.WasmJsDrive.max_program_modules",
                8, 1, 32,
                "maximum WasmBytesLiteral modules allowed before mutating");
REDLINE_TUNABLE(kMaxProgramWasmBytes,
                "mutators.WasmJsDrive.max_program_wasm_bytes", 32768, 512,
                262144,
                "maximum total WasmBytesLiteral bytes allowed before mutating");
REDLINE_TUNABLE(kMaxProgramDrivers, "mutators.WasmJsDrive.max_program_drivers",
                10, 1, 64, "maximum Wasm driver sites allowed before mutating");
REDLINE_TUNABLE(kReentrantMaxDepth, "mutators.WasmJsDrive.max_reentrant_depth",
                2, 1, 8, "maximum recursion depth for re-entrant JS imports");
REDLINE_TUNABLE(kGrowDelta, "mutators.WasmJsDrive.grow_delta", 1, 1, 4,
                "page or slot count passed to memory and table grow");
REDLINE_TUNABLE(kCodeLoggingChance, "mutators.WasmJsDrive.code_logging_chance",
                0.0, 0.0, 1.0,
                "probability to turn on Wasm code logging via native call");
REDLINE_TUNABLE(
    kApiProbesChance, "mutators.WasmJsDrive.api_probes_chance", 0.0, 0.0, 1.0,
    "probability to probe GC WebAssembly Table, Global, and Exception APIs");
REDLINE_TUNABLE(
    kExceptionNativesChance, "mutators.WasmJsDrive.exception_natives_chance",
    0.0, 0.0, 1.0,
    "probability to call Wasm exception test natives on caught exceptions");

enum class DriveMode : uint8_t {
  kOptCaller = 0,
  kTierDrive = 1,
  kMultiInstance = 2,
  kCompilePaths = 3,
  kJspi = 4,
  kWorkerThreads = 5,
  kMemoryLifecycle = 6,
  kModuleLifecycle = 7,
  kExceptionsAndStacks = 8,
  kDebuggerProfiler = 9,
  kJsInline = 10,
  kCrossLink = 11,
};

const char* ModeName(DriveMode mode) {
  switch (mode) {
    case DriveMode::kOptCaller:
      return "opt-caller";
    case DriveMode::kTierDrive:
      return "tier-drive";
    case DriveMode::kMultiInstance:
      return "multi-instance";
    case DriveMode::kCompilePaths:
      return "compile-paths";
    case DriveMode::kJspi:
      return "jspi";
    case DriveMode::kWorkerThreads:
      return "worker-threads";
    case DriveMode::kMemoryLifecycle:
      return "memory-lifecycle";
    case DriveMode::kModuleLifecycle:
      return "module-lifecycle";
    case DriveMode::kExceptionsAndStacks:
      return "exceptions-stacks";
    case DriveMode::kDebuggerProfiler:
      return "debugger-profiler";
    case DriveMode::kJsInline:
      return "js-inline";
    case DriveMode::kCrossLink:
      return "cross-link";
  }
  return "unknown";
}

bool CanInlineJSToWasmSig(const wasm::FunctionSigInfo& sig) {
  if (sig.results.size() > 1) {
    return false;
  }
  auto ok_type = [](const wasm::ValueType& vt) {
    using K = wasm::ValueTypeKind;
    return vt.kind == K::kI32 || vt.kind == K::kI64 || vt.kind == K::kF32 ||
           vt.kind == K::kF64 ||
           (vt.kind == K::kExternRef && vt.nullable && !vt.shared);
  };
  for (const wasm::ValueType& p : sig.params) {
    if (!ok_type(p)) {
      return false;
    }
  }
  for (const wasm::ValueType& r : sig.results) {
    if (!ok_type(r)) {
      return false;
    }
  }
  return true;
}

}  // namespace

namespace wasm_js_drive {

double GcChance() { return kGcChance(); }
int GrowDelta() { return kGrowDelta.AsInt(); }
int MaxExports() { return kMaxExports.AsInt(); }
int MaxProgramModules() { return kMaxProgramModules.AsInt(); }
int MaxResources() { return kMaxResources.AsInt(); }

JsValuePool DriveState::ValuePool() const {
  return JsValuePool{analysis,         numbers,          natives,
                     gc_refs,          bound_wasm_funcs, typed_wasm_funcs,
                     kNullRefChance(), kGcReuseChance(), kEdgeArgChance(),
                     kArgRange.AsInt()};
}

bool DriveState::CanSupplyParam(const wasm::ValueType& vt) const {
  if (!IsJsCompatibleValueType(vt, analysis)) {
    return false;
  }
  if (!vt.IsRef() || vt.nullable) {
    return true;
  }
  using K = wasm::ValueTypeKind;
  switch (vt.kind) {
    case K::kExternRef:
    case K::kAnyRef:
    case K::kEqRef:
    case K::kI31Ref:
    case K::kStringRef:
    case K::kExternString:
      return true;
    case K::kStructRef:
    case K::kArrayRef:
      if (natives) {
        return true;
      }
      for (const CapturedRef& ref : gc_refs) {
        if (analysis.IsSubtypeOf(ref.type, vt)) {
          return true;
        }
      }
      return false;
    case K::kFuncRef:
      return !bound_wasm_funcs.empty();
    case K::kIndexedRef:
      for (const CapturedRef& ref : gc_refs) {
        if (analysis.IsSubtypeOf(ref.type, vt)) {
          return true;
        }
      }
      if (vt.type_index < analysis.types.size() &&
          analysis.types[vt.type_index].kind == wasm::TypeDefKind::kFunction) {
        for (const auto& [sig_idx, name] : typed_wasm_funcs) {
          (void)name;
          if (sig_idx == vt.type_index) {
            return true;
          }
        }
      }
      return false;
    default:
      return false;
  }
}

bool DriveState::IsCallableSignature(const wasm::FunctionSigInfo& sig) const {
  for (const wasm::ValueType& res : sig.results) {
    if (!IsJsCompatibleValueType(res, analysis)) {
      return false;
    }
  }
  for (const wasm::ValueType& p : sig.params) {
    if (!CanSupplyParam(p)) {
      return false;
    }
  }
  return true;
}

Expression* DriveState::MakeDefaultResult(const wasm::ValueType& vt) {
  return wasm_drive::MakeDefaultJsResult(b, ValuePool(), vt);
}

Expression* DriveState::MakeTypedArg(const wasm::ValueType& vt,
                                     bool prefer_alt) {
  return wasm_drive::MakeTypedJsArg(b, ValuePool(), vt, prefer_alt);
}

std::vector<Expression*> DriveState::MakeArgsForSig(
    const wasm::FunctionSigInfo& sig, bool prefer_alt,
    int64_t override_first_i32) {
  std::vector<Expression*> args;
  args.reserve(sig.params.size());
  for (size_t i = 0; i < sig.params.size(); ++i) {
    if (i == 0 && override_first_i32 >= 0 &&
        sig.params[i].kind == wasm::ValueTypeKind::kI32) {
      args.push_back(MakeNum(tree(), static_cast<double>(override_first_i32)));
    } else {
      args.push_back(MakeTypedArg(sig.params[i], prefer_alt));
    }
  }
  return args;
}

BuiltImportObject BuildRuntimeImports(DriveState& ds,
                                      const CompileOptionsInfo& compile_opts,
                                      const ImportBuildOptions& opts) {
  RuntimeImportOptions ropts;
  ropts.suspending = opts.suspending;
  ropts.reentrant = opts.reentrant;
  ropts.reenter_fn_var = opts.reenter_fn_var;
  ropts.depth_var = opts.depth_var;
  ropts.gc_in_callback = opts.gc_in_callback;
  ropts.jspi_async_import_chance = opts.jspi_async_import_chance;
  ropts.max_memory_pages = kMaxConstructedMemoryPages.AsInt();
  ropts.max_table_size = kMaxConstructedTableSize.AsInt();
  ropts.grow_delta = kGrowDelta.AsInt();
  ropts.reentrant_max_depth = kReentrantMaxDepth.AsInt();
  ropts.cb_mode_var = opts.cb_mode_var;
  ropts.enable_exception_stack_callbacks =
      opts.enable_exception_stack_callbacks;
  ropts.enable_debugger_callback = opts.enable_debugger_callback;
  ropts.wasm_throw_fn_var = opts.wasm_throw_fn_var;
  ropts.wasm_tag_var = opts.wasm_tag_var;
  ropts.wasm_tag_params = opts.wasm_tag_params;
  ropts.shared_memory_override_var = opts.shared_memory_override_var;
  ropts.trigger_profiler_sample = opts.trigger_profiler_sample;
  ropts.match_well_known_imports =
      opts.match_well_known_imports && !opts.suspending;
  ropts.match_well_known_imports_chance = opts.match_well_known_imports_chance;
  ropts.cross_link = opts.cross_link;
  return wasm_drive::BuildRuntimeImports(ds.b, ds.ValuePool(), compile_opts,
                                         ropts);
}

size_t FindFirstRefResult(const wasm::FunctionSigInfo& sig,
                          const wasm::ModuleAnalysis& analysis) {
  for (size_t i = 0; i < sig.results.size(); ++i) {
    if (sig.results[i].IsRef() &&
        IsJsCompatibleValueType(sig.results[i], analysis)) {
      return i;
    }
  }
  return SIZE_MAX;
}

// Collects exported functions from `analysis.exports` and binds their metadata.
std::vector<BoundFuncExport> CollectExportedFunctions(
    const wasm::ModuleAnalysis& analysis) {
  std::vector<BoundFuncExport> out;
  for (const wasm::ExportInfo& exp : analysis.exports) {
    if (exp.kind != wasm::ImportExportKind::kFunction ||
        exp.index >= analysis.num_functions) {
      continue;
    }
    BoundFuncExport bf;
    bf.export_name = exp.name;
    bf.func_index = exp.index;
    bf.sig_group = analysis.function_sig_groups[exp.index];
    bf.sig = analysis.FunctionSig(exp.index);
    bf.can_inline_wrapper = CanInlineJSToWasmSig(bf.sig);
    if (const wasm::FunctionAnalysis* def =
            analysis.DefinedFunction(exp.index)) {
      bf.is_defined = true;
      bf.body_size = def->body_size;
    }
    out.push_back(std::move(bf));
  }
  return out;
}

// Binds exported functions onto local `const` variables and registers them for
// `funcref` argument synthesis.
void BindExportedFunctions(DriveState& ds, std::string_view exports_var,
                           std::vector<BoundFuncExport>* funcs,
                           std::vector<Statement*>* out) {
  Tree* t = ds.tree();
  for (BoundFuncExport& bf : *funcs) {
    bf.var_name = ds.b.FreshName("wf");
    out->push_back(mk::Const(t, bf.var_name,
                             OwnPropAccess(t, exports_var, bf.export_name)));
    ds.bound_wasm_funcs.push_back(bf.var_name);
    if (bf.func_index < ds.analysis.function_sig_indices.size()) {
      ds.typed_wasm_funcs.emplace_back(
          ds.analysis.function_sig_indices[bf.func_index], bf.var_name);
    }
  }
}

void EmitFreshInstance(DriveState& ds, std::string_view bytes_var,
                       const CompileOptionsInfo& compile_opts,
                       bool force_extra_builtins,
                       std::string_view import_obj_var,
                       std::string_view* mod_var, std::string_view* exports_var,
                       std::vector<Statement*>* out) {
  wasm_drive::EmitFreshInstance(ds.b, bytes_var, compile_opts,
                                force_extra_builtins, import_obj_var, mod_var,
                                exports_var, out);
}

// Seeds `ds.gc_refs` from exported reference globals of `exports_var`.
void CaptureExportedRefGlobals(DriveState& ds, std::string_view exports_var,
                               std::vector<Statement*>* out) {
  Tree* t = ds.tree();
  int count = 0;
  const int max_res = MaxResources();
  for (const wasm::ExportInfo& exp : ds.analysis.exports) {
    if (count >= max_res) {
      break;
    }
    if (exp.kind != wasm::ImportExportKind::kGlobal ||
        exp.index >= ds.analysis.globals.size()) {
      continue;
    }
    const wasm::ValueType& gt = ds.analysis.globals[exp.index].type;
    if (!gt.IsRef() || !IsJsCompatibleValueType(gt, ds.analysis)) {
      continue;
    }
    std::string_view gval = ds.b.FreshName("wgc");
    out->push_back(mk::Let(t, gval, mk::Null(t)));
    Expression* load =
        mk::Member(t, OwnPropAccess(t, exports_var, exp.name), "value");
    out->push_back(GuardedTry(
        ds.b, {mk::ExprStmt(t, mk::Assign(t, mk::Id(t, gval), load))}));
    ds.gc_refs.push_back(CapturedRef{gval, gt});
    ++count;
  }
}

// Emits JS operations and collection accesses on captured WasmGC values.
void EmitGcObjectJsOps(DriveState& ds, std::vector<Statement*>* out) {
  if (ds.gc_refs.empty()) {
    return;
  }
  Tree* t = ds.tree();
  // Select the first non-null captured value so null globals or trapped calls
  // do not hide real WasmGC objects captured later.
  Expression* pick = mk::Id(t, ds.gc_refs[0].var_name);
  for (size_t i = 1; i < ds.gc_refs.size(); ++i) {
    pick = mk::Logical(t, fast::LogicalOp::kNullish, pick,
                       mk::Id(t, ds.gc_refs[i].var_name));
  }
  std::string_view v0 = ds.b.FreshName("wobj");
  std::string_view v1 = ds.gc_refs.size() > 1 ? ds.gc_refs[1].var_name : v0;
  out->push_back(mk::Const(t, v0, pick));

  // Type, identity comparisons, and Map/Set work on any captured value.
  out->push_back(
      mk::ExprStmt(t, mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, v0))));
  out->push_back(mk::ExprStmt(
      t, mk::Binary(t, BinaryOp::kStrictEq, mk::Id(t, v0), mk::Id(t, v1))));
  out->push_back(
      mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, "Object"), "is",
                                     {mk::Id(t, v0), mk::Id(t, v1)})));

  std::string_view map_var = ds.b.FreshName("wm");
  std::string_view set_var = ds.b.FreshName("ws");
  out->push_back(mk::Const(t, map_var, mk::New(t, mk::Id(t, "Map"), {})));
  out->push_back(
      mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, map_var), "set",
                                     {mk::Id(t, v0), mk::Num(t, 1)})));
  out->push_back(mk::ExprStmt(
      t, mk::CallMethod(t, mk::Id(t, map_var), "get", {mk::Id(t, v0)})));
  out->push_back(mk::Const(t, set_var, mk::New(t, mk::Id(t, "Set"), {})));
  out->push_back(mk::ExprStmt(
      t, mk::CallMethod(t, mk::Id(t, set_var), "add", {mk::Id(t, v0)})));
  out->push_back(mk::ExprStmt(
      t, mk::CallMethod(t, mk::Id(t, set_var), "has", {mk::Id(t, v1)})));

  // Property access, Object inspection and WeakMap/WeakSet require a non-null
  // object or function value.
  Expression* is_non_null_obj = mk::Logical(
      t, fast::LogicalOp::kAnd,
      mk::Binary(t, BinaryOp::kStrictNotEq, mk::Id(t, v0), mk::Null(t)),
      mk::Logical(t, fast::LogicalOp::kOr,
                  mk::Binary(t, BinaryOp::kStrictEq,
                             mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, v0)),
                             mk::Str(t, "object")),
                  mk::Binary(t, BinaryOp::kStrictEq,
                             mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, v0)),
                             mk::Str(t, "function"))));

  std::string_view wmap_var = ds.b.FreshName("wwm");
  std::string_view wset_var = ds.b.FreshName("wws");
  std::vector<Statement*> obj_ops = {
      GuardedTry(
          ds.b,
          {mk::ExprStmt(t, mk::Member(t, mk::Id(t, v0), "x")),
           mk::ExprStmt(t, mk::Index(t, mk::Id(t, v0), mk::Num(t, 0))),
           mk::ExprStmt(t, mk::Assign(t, mk::Member(t, mk::Id(t, v0), "x"),
                                      mk::Num(t, 1)))}),
      GuardedTry(
          ds.b,
          {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, "Object"), "keys",
                                          {mk::Id(t, v0)})),
           mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, "Object"),
                                          "getPrototypeOf", {mk::Id(t, v0)}))}),
      GuardedTry(
          ds.b,
          {mk::Const(t, wmap_var, mk::New(t, mk::Id(t, "WeakMap"), {})),
           mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, wmap_var), "set",
                                          {mk::Id(t, v0), mk::Num(t, 2)})),
           mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, wmap_var), "get",
                                          {mk::Id(t, v0)})),
           mk::Const(t, wset_var, mk::New(t, mk::Id(t, "WeakSet"), {})),
           mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, wset_var), "add",
                                          {mk::Id(t, v0)}))}),
  };
  out->push_back(mk::If(t, is_non_null_obj, mk::Block(t, std::move(obj_ops))));
}

// Returns an exported callable function matching reachability preference.
const BoundFuncExport* PickPreferredCallable(
    const DriveState& ds, const std::vector<BoundFuncExport>& funcs,
    bool prefer_import_reach, bool prefer_throw_reach) {
  auto is_callable = [&](const BoundFuncExport& bf) {
    return ds.IsCallableSignature(bf.sig);
  };
  if (prefer_throw_reach) {
    std::vector<uint32_t> throwing_funcs;
    for (const wasm::FunctionAnalysis& fa : ds.analysis.functions) {
      for (const wasm::InstructionRecord& inst : fa.instructions) {
        std::string_view name(inst.opcode_name);
        if (name == "throw" || name == "throw_ref") {
          throwing_funcs.push_back(fa.index);
          break;
        }
      }
    }
    for (const BoundFuncExport& bf : funcs) {
      if (!is_callable(bf)) {
        continue;
      }
      for (uint32_t tf : throwing_funcs) {
        if (bf.func_index == tf ||
            ds.analysis.CanFunctionReach(bf.func_index, tf)) {
          return &bf;
        }
      }
    }
  }
  if (prefer_import_reach) {
    for (const BoundFuncExport& bf : funcs) {
      if (!is_callable(bf)) {
        continue;
      }
      if (bf.func_index < ds.analysis.func_reaches_all.size() &&
          ds.analysis.func_reaches_all[bf.func_index] != 0) {
        return &bf;
      }
    }
  }
  for (const BoundFuncExport& bf : funcs) {
    if (is_callable(bf)) {
      return &bf;
    }
  }
  return nullptr;
}

Statement* MakeCallFnStmt(DriveState& ds, std::string_view fn_var,
                          const wasm::FunctionSigInfo& sig, bool prefer_alt) {
  Tree* t = ds.tree();
  return IfFunctionGuard(
      t, fn_var,
      {GuardedTry(ds.b, {mk::ExprStmt(t, mk::Call(t, mk::Id(t, fn_var),
                                                  ds.MakeArgsForSig(
                                                      sig, prefer_alt)))})});
}

Expression* BuildHasD8PropExpr(Tree* t, std::string_view prop) {
  return mk::Logical(t, fast::LogicalOp::kAnd,
                     mk::Binary(t, BinaryOp::kStrictEq,
                                mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, "d8")),
                                mk::Str(t, "object")),
                     mk::Logical(t, fast::LogicalOp::kAnd, mk::Id(t, "d8"),
                                 mk::Member(t, mk::Id(t, "d8"), prop)));
}

void MaybeEmitCodeLogging(DriveState& ds, std::vector<Statement*>* out) {
  if (!ds.natives || kCodeLoggingChance() <= 0.0 ||
      !ds.rng().Chance(kCodeLoggingChance())) {
    return;
  }
  Tree* t = ds.tree();
  out->push_back(
      mk::ExprStmt(t, mk::Native(t, "EnableCodeLoggingForTesting", {})));
}

void MaybeEmitJsApiProbes(DriveState& ds, std::string_view tag_var,
                          std::vector<Statement*>* out) {
  if (kApiProbesChance() <= 0.0 || !ds.rng().Chance(kApiProbesChance())) {
    return;
  }
  Tree* t = ds.tree();
  static constexpr std::array<const char*, 7> kTableKinds = {
      "anyref", "eqref",     "structref", "arrayref",
      "i31ref", "stringref", "externref",
  };
  for (const char* elem : kTableKinds) {
    std::string_view tv = ds.b.FreshName("wgt");
    Expression* desc = mk::Object(t, {mk::Prop(t, "element", mk::Str(t, elem)),
                                      mk::Prop(t, "initial", mk::Num(t, 1)),
                                      mk::Prop(t, "maximum", mk::Num(t, 3))});
    out->push_back(GuardedTry(
        ds.b,
        {mk::Const(t, tv,
                   mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Table"),
                           {desc, mk::Null(t)})),
         mk::ExprStmt(t,
                      mk::CallMethod(t, mk::Id(t, tv), "get", {mk::Num(t, 0)})),
         GuardedTry(
             ds.b,
             {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, tv), "set",
                                             {mk::Num(t, 0), mk::Num(t, 7)}))}),
         GuardedTry(ds.b,
                    {mk::ExprStmt(
                        t, mk::CallMethod(t, mk::Id(t, tv), "grow",
                                          {mk::Num(t, 1), mk::Null(t)}))})}));
  }
  // Probe invalid Table descriptor and bounds errors.
  out->push_back(GuardedTry(
      ds.b,
      {mk::ExprStmt(
          t,
          mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Table"),
                  {mk::Object(t, {mk::Prop(t, "element", mk::Str(t, "badref")),
                                  mk::Prop(t, "initial", mk::Num(t, 1))})}))}));
  out->push_back(GuardedTry(
      ds.b,
      {mk::ExprStmt(
          t, mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Table"),
                     {mk::Object(
                         t, {mk::Prop(t, "element", mk::Str(t, "externref")),
                             mk::Prop(t, "initial", mk::Num(t, 4)),
                             mk::Prop(t, "maximum", mk::Num(t, 1))})}))}));

  // Probe GC, exnref, v128, and error Global paths.
  static constexpr std::array<const char*, 8> kGlobalKinds = {
      "anyref", "eqref",  "structref", "arrayref",
      "i31ref", "exnref", "v128",      "badval",
  };
  for (const char* kind : kGlobalKinds) {
    std::string_view gv = ds.b.FreshName("wgg");
    Expression* init_val = std::string_view(kind) == "i31ref"
                               ? static_cast<Expression*>(mk::Num(t, 5))
                               : mk::Null(t);
    out->push_back(GuardedTry(
        ds.b,
        {mk::Const(t, gv,
                   mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Global"),
                           {mk::Object(
                                t, {mk::Prop(t, "value", mk::Str(t, kind)),
                                    mk::Prop(t, "mutable", mk::Bool(t, true))}),
                            init_val})),
         mk::ExprStmt(t, mk::Member(t, mk::Id(t, gv), "value")),
         GuardedTry(ds.b,
                    {mk::ExprStmt(
                        t, mk::Assign(t, mk::Member(t, mk::Id(t, gv), "value"),
                                      mk::Object(t, {})))})}));
  }
  out->push_back(GuardedTry(
      ds.b,
      {mk::ExprStmt(
          t,
          mk::Assign(
              t,
              mk::Member(
                  t,
                  mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Global"),
                          {mk::Object(
                               t, {mk::Prop(t, "value", mk::Str(t, "i32")),
                                   mk::Prop(t, "mutable", mk::Bool(t, false))}),
                           mk::Num(t, 1)}),
                  "value"),
              mk::Num(t, 2)))}));

  // Probe Exception traceStack, getArg, is, and invalid argument paths.
  std::string_view own_tag = ds.b.FreshName("wet1");
  std::string_view alt_tag = ds.b.FreshName("wet2");
  std::string_view ex_obj = ds.b.FreshName("weo");
  std::vector<Statement*> ex_stmts = {
      mk::Const(
          t, own_tag,
          mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Tag"),
                  {mk::Object(
                      t, {mk::Prop(t, "parameters",
                                   mk::Array(t, {mk::Str(t, "i32"),
                                                 mk::Str(t, "anyref")}))})})),
      mk::Const(
          t, alt_tag,
          mk::New(
              t, mk::Member(t, mk::Id(t, "WebAssembly"), "Tag"),
              {mk::Object(t, {mk::Prop(t, "parameters",
                                       mk::Array(t, {mk::Str(t, "i32")}))})})),
      mk::Const(
          t, ex_obj,
          mk::New(
              t, mk::Member(t, mk::Id(t, "WebAssembly"), "Exception"),
              {mk::Id(t, own_tag), mk::Array(t, {mk::Num(t, 42), mk::Null(t)}),
               mk::Object(t, {mk::Prop(t, "traceStack", mk::Bool(t, true))})})),
      mk::ExprStmt(t, mk::Member(t, mk::Id(t, ex_obj), "stack")),
      mk::ExprStmt(
          t, mk::CallMethod(t, mk::Id(t, ex_obj), "is", {mk::Id(t, own_tag)})),
      mk::ExprStmt(
          t, mk::CallMethod(t, mk::Id(t, ex_obj), "is", {mk::Id(t, alt_tag)})),
      mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, ex_obj), "getArg",
                                     {mk::Id(t, own_tag), mk::Num(t, 0)})),
      GuardedTry(ds.b,
                 {mk::ExprStmt(
                     t, mk::CallMethod(t, mk::Id(t, ex_obj), "getArg",
                                       {mk::Id(t, own_tag), mk::Num(t, 99)}))}),
      GuardedTry(ds.b,
                 {mk::ExprStmt(
                     t, mk::CallMethod(t, mk::Id(t, ex_obj), "getArg",
                                       {mk::Id(t, alt_tag), mk::Num(t, 0)}))}),
      GuardedTry(
          ds.b,
          {mk::ExprStmt(
              t,
              mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Exception"),
                      {mk::Id(t, own_tag), mk::Array(t, {})}))}),
      GuardedTry(
          ds.b,
          {mk::ExprStmt(
              t,
              mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Exception"),
                      {mk::Id(t, own_tag),
                       mk::Array(t, {mk::Num(t, 1), mk::Null(t)}),
                       mk::Num(t, 1)}))}),
  };
  if (ds.natives && kExceptionNativesChance() > 0.0 &&
      ds.rng().Chance(kExceptionNativesChance())) {
    ex_stmts.push_back(GuardedTry(
        ds.b, {mk::ExprStmt(t, mk::Native(t, "GetWasmExceptionValues",
                                          {mk::Id(t, ex_obj)}))}));
  }
  if (!tag_var.empty()) {
    ex_stmts.push_back(GuardedTry(
        ds.b, {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, ex_obj), "is",
                                              {mk::Id(t, tag_var)}))}));
  }
  out->push_back(GuardedTry(ds.b, std::move(ex_stmts)));
}

Statement* BuildInspectWasmExceptionStmt(DriveState& ds,
                                         std::string_view ex_var,
                                         std::string_view tag_var,
                                         std::string_view tag_inst_var) {
  Tree* t = ds.tree();
  auto make_ex_matches_tag = [&]() {
    return mk::Logical(
        t, fast::LogicalOp::kAnd,
        mk::Binary(t, BinaryOp::kInstanceof, mk::Id(t, tag_var),
                   mk::Member(t, mk::Id(t, "WebAssembly"), "Tag")),
        mk::CallMethod(t, mk::Id(t, ex_var), "is", {mk::Id(t, tag_var)}));
  };
  std::vector<Statement*> body = {
      GuardedTry(ds.b,
                 {mk::ExprStmt(t, mk::Member(t, mk::Id(t, ex_var), "stack"))}),
      GuardedTry(
          ds.b,
          {mk::If(
              t, make_ex_matches_tag(),
              mk::Block(t, {mk::ExprStmt(
                               t, mk::CallMethod(t, mk::Id(t, ex_var), "getArg",
                                                 {mk::Id(t, tag_var),
                                                  mk::Num(t, 0)}))}))}),
  };
  if (ds.natives && kExceptionNativesChance() > 0.0 &&
      ds.rng().Chance(kExceptionNativesChance())) {
    body.push_back(GuardedTry(
        ds.b, {mk::ExprStmt(t, mk::Native(t, "GetWasmExceptionValues",
                                          {mk::Id(t, ex_var)}))}));
    if (!tag_inst_var.empty()) {
      Expression* inst_valid =
          mk::Binary(t, BinaryOp::kInstanceof, mk::Id(t, tag_inst_var),
                     mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"));
      Expression* match_cond = mk::Logical(t, fast::LogicalOp::kAnd, inst_valid,
                                           make_ex_matches_tag());
      body.push_back(GuardedTry(
          ds.b,
          {mk::If(
              t, match_cond,
              mk::Block(t, {mk::ExprStmt(
                               t, mk::Native(t, "GetWasmExceptionTagId",
                                             {mk::Id(t, ex_var),
                                              mk::Id(t, tag_inst_var)}))}))}));
    }
  }
  Expression* is_wex =
      mk::Binary(t, BinaryOp::kInstanceof, mk::Id(t, ex_var),
                 mk::Member(t, mk::Id(t, "WebAssembly"), "Exception"));
  return mk::If(t, is_wex, mk::Block(t, std::move(body)));
}

}  // namespace wasm_js_drive

WasmJsDriveMutator::WasmJsDriveMutator()
    : Mutator("WasmJsDrive",
              "inserts JavaScript code to drive an existing Wasm module", 0,
              false) {}

bool WasmJsDriveMutator::Mutate(Builder& b, MutationContext& ctx) {
  const WasmProgramLimits limits{kMaxProgramModules.AsInt(),
                                 kMaxProgramWasmBytes.AsInt(),
                                 kMaxProgramDrivers.AsInt()};
  if (ExceedsWasmProgramLimits(CollectWasmProgramStats(b), limits)) {
    return false;
  }
  std::vector<Node*> candidates = b.Collect([&b](Node* n) {
    return n->Is<WasmBytesLiteral>() &&
           n->Cast<WasmBytesLiteral>()->bytes.size() >= wasm::kWasmHeaderSize &&
           !IsInsideWorkerCallback(b, n);
  });
  if (candidates.empty()) {
    return false;
  }

  Random& r = b.rng();
  const bool single_module = candidates.size() == 1;
  // Shuffle candidate indices deterministically so a corrupt literal does not
  // block other valid modules in the same program.
  std::vector<size_t> order(candidates.size());
  for (size_t i = 0; i < candidates.size(); ++i) {
    order[i] = i;
  }
  for (size_t i = order.size(); i > 1; --i) {
    const size_t j = r.Index(i);
    std::swap(order[i - 1], order[j]);
  }

  std::shared_ptr<const wasm::ModuleAnalysis> analysis;
  TargetBinding binding;
  CompileOptionsInfo compile_opts;
  std::array<double, kNumDriveModes> raw_weights{};
  double total_weight = 0.0;
  for (size_t idx : order) {
    auto* lit = candidates[idx]->Cast<WasmBytesLiteral>();
    std::shared_ptr<const wasm::ModuleAnalysis> a =
        wasm::AnalyzeModule(lit->bytes);
    if (a == nullptr) {
      continue;
    }
    const CompileOptionsInfo cand_compile_opts = DetectCompileOptions(*a);
    const bool has_func_exports =
        std::ranges::any_of(a->exports, [](const wasm::ExportInfo& exp) {
          return exp.kind == wasm::ImportExportKind::kFunction;
        });
    const bool has_runtime_func_imports =
        std::ranges::any_of(a->imports, [&](const wasm::ImportInfo& imp) {
          return imp.kind == wasm::ImportExportKind::kFunction &&
                 !cand_compile_opts.IsCompileTimeImport(imp, *a);
        });
    const std::array<double, kNumDriveModes> cand_raw_weights = {
        has_func_exports ? kOptCallerWeight() : 0.0,
        has_func_exports ? kTierDriveWeight() : 0.0,
        kMultiInstanceWeight(),
        kCompilePathsWeight(),
        has_func_exports ? kJspiWeight() : 0.0,
        kWorkerThreadsWeight(),
        kMemoryLifecycleWeight(),
        kModuleLifecycleWeight(),
        kExceptionsStacksWeight() * (has_func_exports ? 1.0 : 0.0),
        kDebuggerProfilerWeight(),
        kJsInlineWeight(),
        has_runtime_func_imports ? kCrossLinkWeight() : 0.0,
    };
    double cand_total = 0.0;
    for (double w : cand_raw_weights) {
      if (w > 0.0) {
        cand_total += w;
      }
    }
    if (cand_total <= 0.0) {
      continue;
    }
    TargetBinding cand;
    if (!ResolveTargetBinding(b, lit, single_module,
                              kMaxInlineCloneBytes.AsInt(), &cand)) {
      continue;
    }
    analysis = std::move(a);
    binding = cand;
    compile_opts = cand_compile_opts;
    raw_weights = cand_raw_weights;
    total_weight = cand_total;
    break;
  }
  if (analysis == nullptr || total_weight <= 0.0) {
    return false;
  }

  std::vector<double> weights(kNumDriveModes, 0.0);
  for (size_t i = 0; i < kNumDriveModes; ++i) {
    if (raw_weights[i] > 0.0) {
      weights[i] = raw_weights[i];
    }
  }

  const std::vector<double>& numbers = wasm::InterestingNumbers(ctx.env);

  // Try the weighted mode first, then fall back to another enabled mode if a
  // module has no JS-callable function exports.
  std::vector<DriveMode> attempts;
  const DriveMode first_mode = static_cast<DriveMode>(r.Weighted(weights));
  attempts.push_back(first_mode);
  for (size_t i = 0; i < kNumDriveModes; ++i) {
    const DriveMode m = static_cast<DriveMode>(i);
    if (m != first_mode && weights[i] > 0.0) {
      attempts.push_back(m);
    }
  }

  for (DriveMode mode : attempts) {
    std::vector<Statement*> emitted;
    if (binding.bytes_setup_stmt != nullptr) {
      emitted.push_back(binding.bytes_setup_stmt);
    }
    wasm_js_drive::DriveState ds{b, *analysis, numbers, natives_, {}, {}, {}};
    std::string detail;
    bool ok = false;
    switch (mode) {
      case DriveMode::kOptCaller:
        ok = wasm_js_drive::EmitOptCallerMode(ds, binding, compile_opts,
                                              &emitted, &detail);
        break;
      case DriveMode::kTierDrive:
        ok = wasm_js_drive::EmitTierDriveMode(ds, binding, compile_opts,
                                              &emitted, &detail);
        break;
      case DriveMode::kMultiInstance:
        ok = wasm_js_drive::EmitMultiInstanceMode(ds, binding, compile_opts,
                                                  &emitted, &detail);
        break;
      case DriveMode::kCompilePaths:
        ok = wasm_js_drive::EmitCompilePathsMode(ds, binding, compile_opts,
                                                 &emitted, &detail);
        break;
      case DriveMode::kJspi:
        ok = wasm_js_drive::EmitJspiMode(ds, binding, compile_opts, &emitted,
                                         &detail);
        break;
      case DriveMode::kWorkerThreads:
        ok = wasm_js_drive::EmitWorkerThreadsMode(ds, binding, compile_opts,
                                                  &emitted, &detail);
        break;
      case DriveMode::kMemoryLifecycle:
        ok = wasm_js_drive::EmitMemoryLifecycleMode(ds, binding, compile_opts,
                                                    &emitted, &detail);
        break;
      case DriveMode::kModuleLifecycle:
        ok = wasm_js_drive::EmitModuleLifecycleMode(ds, binding, compile_opts,
                                                    &emitted, &detail);
        break;
      case DriveMode::kExceptionsAndStacks:
        ok = wasm_js_drive::EmitExceptionsAndStacksMode(
            ds, binding, compile_opts, &emitted, &detail);
        break;
      case DriveMode::kDebuggerProfiler:
        ok = wasm_js_drive::EmitDebuggerProfilerMode(ds, binding, compile_opts,
                                                     &emitted, &detail);
        break;
      case DriveMode::kJsInline:
        ok = wasm_js_drive::EmitJsInlineMode(ds, binding, compile_opts,
                                             &emitted, &detail);
        break;
      case DriveMode::kCrossLink:
        ok = wasm_js_drive::EmitCrossLinkMode(ds, binding, compile_opts,
                                              &emitted, &detail);
        break;
    }
    if (!ok || emitted.empty()) {
      continue;
    }
    if (binding.hoist_before_stmt) {
      // Replace the inline `new Uint8Array(lit)` with `bytes_var` and insert
      // its declaration before the original statement.
      if (!b.Replace(binding.hoist_replace_node,
                     mk::Id(b.tree(), binding.bytes_var))) {
        return false;
      }
      b.Insert(binding.hoist_slot, binding.hoist_decl_stmt);
      // Shift insertion index by 1 because the hoist inserted before it.
      binding.insert_slot.index += 1;
    }
    b.InsertAll(binding.insert_slot, emitted);
    ctx.detail =
        detail.empty() ? std::string("WasmJsDrive ") + ModeName(mode) : detail;
    return true;
  }

  return false;
}

}  // namespace redline
