// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Internal shared state, runtime helpers, and mode entry points for
// `WasmJsDrive`.

#ifndef V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_JS_DRIVE_INTERNAL_H_
#define V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_JS_DRIVE_INTERNAL_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "experimental/redline/core/builder.h"
#include "experimental/redline/core/random.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/fast/tree.h"
#include "experimental/redline/mutators/wasm_drive_helpers.h"
#include "experimental/redline/wasm/typing.h"

namespace redline {
namespace wasm_js_drive {

struct BoundFuncExport {
  std::string export_name;
  std::string_view var_name;
  uint32_t func_index = 0;
  uint32_t sig_group = 0;
  uint32_t body_size = UINT32_MAX;
  bool is_defined = false;
  bool can_inline_wrapper = false;
  wasm::FunctionSigInfo sig;
};

struct DriveState {
  Builder& b;
  const wasm::ModuleAnalysis& analysis;
  const std::vector<double>& numbers;
  bool natives = true;
  std::vector<wasm_drive::CapturedRef> gc_refs;
  std::vector<std::string_view> bound_wasm_funcs;
  std::vector<std::pair<uint32_t, std::string_view>> typed_wasm_funcs;

  fast::Tree* tree() { return b.tree(); }
  Random& rng() { return b.rng(); }

  wasm_drive::JsValuePool ValuePool() const;
  bool CanSupplyParam(const wasm::ValueType& vt) const;
  bool IsCallableSignature(const wasm::FunctionSigInfo& sig) const;
  fast::Expression* MakeDefaultResult(const wasm::ValueType& vt);
  fast::Expression* MakeTypedArg(const wasm::ValueType& vt,
                                 bool prefer_alt = false);
  std::vector<fast::Expression*> MakeArgsForSig(
      const wasm::FunctionSigInfo& sig, bool prefer_alt = false,
      int64_t override_first_i32 = -1);
};

struct ImportBuildOptions {
  bool suspending = false;
  double jspi_async_import_chance = 0.7;
  bool reentrant = false;
  std::string_view reenter_fn_var;
  std::string_view depth_var;
  bool gc_in_callback = false;
  std::string_view cb_mode_var;
  bool enable_exception_stack_callbacks = false;
  bool enable_debugger_callback = false;
  std::string_view wasm_throw_fn_var;
  std::string_view wasm_tag_var;
  std::vector<wasm::ValueType> wasm_tag_params;
  std::string_view shared_memory_override_var;
  bool trigger_profiler_sample = false;
  bool match_well_known_imports = false;
  double match_well_known_imports_chance = 0.75;
  const wasm_drive::CrossLinkOptions* cross_link = nullptr;
};

double GcChance();
int GrowDelta();
int MaxExports();
int MaxProgramModules();
int MaxResources();

size_t FindFirstRefResult(const wasm::FunctionSigInfo& sig,
                          const wasm::ModuleAnalysis& analysis);

wasm_drive::BuiltImportObject BuildRuntimeImports(
    DriveState& ds, const wasm_drive::CompileOptionsInfo& compile_opts,
    const ImportBuildOptions& opts);

std::vector<BoundFuncExport> CollectExportedFunctions(
    const wasm::ModuleAnalysis& analysis);

void BindExportedFunctions(DriveState& ds, std::string_view exports_var,
                           std::vector<BoundFuncExport>* funcs,
                           std::vector<fast::Statement*>* out);

void EmitFreshInstance(DriveState& ds, std::string_view bytes_var,
                       const wasm_drive::CompileOptionsInfo& compile_opts,
                       bool force_extra_builtins,
                       std::string_view import_obj_var,
                       std::string_view* mod_var, std::string_view* exports_var,
                       std::vector<fast::Statement*>* out);

void CaptureExportedRefGlobals(DriveState& ds, std::string_view exports_var,
                               std::vector<fast::Statement*>* out);

void EmitGcObjectJsOps(DriveState& ds, std::vector<fast::Statement*>* out);

const BoundFuncExport* PickPreferredCallable(
    const DriveState& ds, const std::vector<BoundFuncExport>& funcs,
    bool prefer_import_reach, bool prefer_throw_reach);

fast::Statement* MakeCallFnStmt(DriveState& ds, std::string_view fn_var,
                                const wasm::FunctionSigInfo& sig,
                                bool prefer_alt = false);

fast::Expression* BuildHasD8PropExpr(fast::Tree* t, std::string_view prop);

void MaybeEmitCodeLogging(DriveState& ds, std::vector<fast::Statement*>* out);

void MaybeEmitJsApiProbes(DriveState& ds, std::string_view tag_var,
                          std::vector<fast::Statement*>* out);

fast::Statement* BuildInspectWasmExceptionStmt(DriveState& ds,
                                               std::string_view ex_var,
                                               std::string_view tag_var,
                                               std::string_view tag_inst_var);

// Mode entry points implemented in per-mode translation units.
bool EmitOptCallerMode(DriveState& ds, const wasm_drive::TargetBinding& binding,
                       const wasm_drive::CompileOptionsInfo& compile_opts,
                       std::vector<fast::Statement*>* out, std::string* detail);
bool EmitTierDriveMode(DriveState& ds, const wasm_drive::TargetBinding& binding,
                       const wasm_drive::CompileOptionsInfo& compile_opts,
                       std::vector<fast::Statement*>* out, std::string* detail);
bool EmitMultiInstanceMode(DriveState& ds,
                           const wasm_drive::TargetBinding& binding,
                           const wasm_drive::CompileOptionsInfo& compile_opts,
                           std::vector<fast::Statement*>* out,
                           std::string* detail);
bool EmitCompilePathsMode(DriveState& ds,
                          const wasm_drive::TargetBinding& binding,
                          const wasm_drive::CompileOptionsInfo& compile_opts,
                          std::vector<fast::Statement*>* out,
                          std::string* detail);
bool EmitJspiMode(DriveState& ds, const wasm_drive::TargetBinding& binding,
                  const wasm_drive::CompileOptionsInfo& compile_opts,
                  std::vector<fast::Statement*>* out, std::string* detail);
bool EmitWorkerThreadsMode(DriveState& ds,
                           const wasm_drive::TargetBinding& binding,
                           const wasm_drive::CompileOptionsInfo& compile_opts,
                           std::vector<fast::Statement*>* out,
                           std::string* detail);
bool EmitMemoryLifecycleMode(DriveState& ds,
                             const wasm_drive::TargetBinding& binding,
                             const wasm_drive::CompileOptionsInfo& compile_opts,
                             std::vector<fast::Statement*>* out,
                             std::string* detail);
bool EmitModuleLifecycleMode(DriveState& ds,
                             const wasm_drive::TargetBinding& binding,
                             const wasm_drive::CompileOptionsInfo& compile_opts,
                             std::vector<fast::Statement*>* out,
                             std::string* detail);
bool EmitExceptionsAndStacksMode(
    DriveState& ds, const wasm_drive::TargetBinding& binding,
    const wasm_drive::CompileOptionsInfo& compile_opts,
    std::vector<fast::Statement*>* out, std::string* detail);
bool EmitDebuggerProfilerMode(
    DriveState& ds, const wasm_drive::TargetBinding& binding,
    const wasm_drive::CompileOptionsInfo& compile_opts,
    std::vector<fast::Statement*>* out, std::string* detail);
bool EmitJsInlineMode(DriveState& ds, wasm_drive::TargetBinding& binding,
                      const wasm_drive::CompileOptionsInfo& compile_opts,
                      std::vector<fast::Statement*>* out, std::string* detail);
bool EmitCrossLinkMode(DriveState& ds, const wasm_drive::TargetBinding& binding,
                       const wasm_drive::CompileOptionsInfo& compile_opts,
                       std::vector<fast::Statement*>* out, std::string* detail);

}  // namespace wasm_js_drive
}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_JS_DRIVE_INTERNAL_H_
