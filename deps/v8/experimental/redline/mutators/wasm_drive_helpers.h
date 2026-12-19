// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Shared JavaScript AST, runtime-import and target-binding helpers for
// WebAssembly mutators.

#ifndef V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_DRIVE_HELPERS_H_
#define V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_DRIVE_HELPERS_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "experimental/redline/core/builder.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/wasm/typing.h"

namespace redline {
namespace wasm_drive {

struct CompileOptionsInfo {
  bool needs_js_string = false;
  bool needs_text_decoder = false;
  bool needs_text_encoder = false;
  bool needs_js_prototypes = false;
  std::string string_constants_module;

  bool AnyRequired() const {
    return needs_js_string || needs_text_decoder || needs_text_encoder ||
           needs_js_prototypes || !string_constants_module.empty();
  }

  bool IsCompileTimeImport(const wasm::ImportInfo& imp,
                           const wasm::ModuleAnalysis& analysis) const;
};

struct TargetBinding {
  fast::WasmBytesLiteral* lit = nullptr;
  Builder::Slot insert_slot;
  std::string_view bytes_var;
  std::string_view existing_exports_var;
  fast::Statement* bytes_setup_stmt = nullptr;
  bool hoist_before_stmt = false;
  Builder::Slot hoist_slot;
  fast::Node* hoist_replace_node = nullptr;
  fast::Statement* hoist_decl_stmt = nullptr;
  fast::WasmBytesLiteral* cloned_lit = nullptr;
};

struct WasmProgramStats {
  size_t module_literals = 0;
  size_t module_bytes = 0;
  size_t driver_blocks = 0;
};

struct WasmProgramLimits {
  int max_modules = 2;
  int max_wasm_bytes = 8192;
  int max_drivers = 2;
};

WasmProgramStats CollectWasmProgramStats(Builder& b);
bool ExceedsWasmProgramLimits(const WasmProgramStats& stats,
                              const WasmProgramLimits& limits);

struct CapturedRef {
  std::string_view var_name;
  wasm::ValueType type;
};

// Candidate exported Wasm function usable for cross-module `kWasmToWasm`
// import wiring.
struct CrossLinkWasmProvider {
  uint32_t canonical_id = 0;
  // Type canonicalizer epoch for `canonical_id`.
  uint64_t epoch = 0;
  // Variable holding a direct function alias or an exports object.
  std::string var_name;
  // Non-empty when `var_name` is an exports object rather than a function.
  std::string export_name;
  bool is_alias = false;
};

// Options enabling cross-module Wasm linking, scope JS function forwarding,
// V8 callable shapes, and evil import stubs in `BuildRuntimeImports`.
struct CrossLinkOptions {
  bool enabled = false;
  std::vector<CrossLinkWasmProvider> wasm_providers;
  std::vector<std::string_view> visible_js_funcs;
  std::string_view grow_memory_var;
  std::string_view grow_table_var;
  double wasm_to_wasm_chance = 0.75;
  double js_func_chance = 0.65;
  double callable_shape_chance = 0.45;
  double evil_import_chance = 0.45;
  int max_depth = 2;
  int call_budget = 32;
  int* remaining_helper_modules = nullptr;
};

struct RuntimeImportOptions {
  bool suspending = false;
  bool reentrant = false;
  std::string_view reenter_fn_var;
  std::string_view depth_var;
  bool gc_in_callback = false;
  double jspi_async_import_chance = 0.7;
  int max_memory_pages = 256;
  int max_table_size = 1024;
  int grow_delta = 1;
  int reentrant_max_depth = 2;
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
  const CrossLinkOptions* cross_link = nullptr;
};

struct SharedResourceBinding {
  std::string_view var_name;
  uint32_t index = 0;
};

struct BuiltImportObject {
  std::vector<fast::Statement*> setup_stmts;
  std::string_view import_obj_var;
  std::vector<SharedResourceBinding> shared_memories;
  std::vector<SharedResourceBinding> shared_tables;
  std::vector<SharedResourceBinding> shared_globals;
  std::vector<SharedResourceBinding> shared_tags;
};

struct JsValuePool {
  const wasm::ModuleAnalysis& analysis;
  std::span<const double> numbers;
  bool natives = true;
  std::span<const CapturedRef> gc_refs;
  std::span<const std::string_view> bound_wasm_funcs;
  std::span<const std::pair<uint32_t, std::string_view>> typed_wasm_funcs;
  double null_ref_chance = 0.3;
  double gc_reuse_chance = 0.7;
  double edge_arg_chance = 0.35;
  int arg_range = 64;
};

bool IsJsReservedWord(std::string_view s);
bool IsSafePropertyIdent(std::string_view s);

fast::Expression* PropAccess(fast::Tree* t, fast::Expression* obj,
                             std::string_view name);
fast::Expression* MakeNullProtoObject(fast::Tree* t);
fast::Expression* OwnPropAccess(fast::Tree* t, std::string_view obj_var,
                                std::string_view name);
fast::Property* SafeProp(fast::Tree* t, std::string_view key,
                         fast::Expression* value);

fast::Expression* MakeNum(fast::Tree* t, double value);
fast::Expression* MakeI64(fast::Tree* t, int64_t value);
fast::Expression* MakeU64BigInt(fast::Tree* t, uint64_t value);
fast::Expression* MakeLimitValue(fast::Tree* t, uint64_t value, bool is_64);

fast::Statement* GuardedTry(Builder& b, std::vector<fast::Statement*> body);
fast::Statement* MaybeGcStmt(Builder& b);
fast::Statement* IfFunctionGuard(fast::Tree* t, std::string_view fn_name,
                                 std::vector<fast::Statement*> body);

bool IsJsCompatibleValueType(const wasm::ValueType& vt,
                             const wasm::ModuleAnalysis& analysis);
std::string_view JsApiTypeName(const wasm::ValueType& vt, bool for_table);

CompileOptionsInfo DetectCompileOptions(const wasm::ModuleAnalysis& analysis);
fast::Expression* BuildCompileOptionsExpr(fast::Tree* t,
                                          const CompileOptionsInfo& opts,
                                          bool force_extra_builtins);

bool IsTerminatorStatement(const fast::Statement* s);
bool IsInsideWorkerCallback(Builder& b, fast::Node* node);
size_t SafeAppendIndex(const std::vector<fast::Statement*>& list,
                       size_t after_index);

bool ResolveTargetBinding(Builder& b, fast::WasmBytesLiteral* lit,
                          bool single_module_in_program,
                          int max_inline_clone_bytes, TargetBinding* out);

fast::Expression* MakeDefaultJsResult(Builder& b, const JsValuePool& pool,
                                      const wasm::ValueType& vt);
fast::Expression* MakeFreshJsRefArg(Builder& b, const JsValuePool& pool,
                                    const wasm::ValueType& vt);
fast::Expression* MakeTypedJsArg(Builder& b, const JsValuePool& pool,
                                 const wasm::ValueType& vt,
                                 bool prefer_alt = false);
fast::Expression* BindPrototypeCall(fast::Tree* t, fast::Expression* target);

BuiltImportObject BuildRuntimeImports(Builder& b, const JsValuePool& pool,
                                      const CompileOptionsInfo& compile_opts,
                                      const RuntimeImportOptions& opts);

void EmitFreshInstance(Builder& b, std::string_view bytes_var,
                       const CompileOptionsInfo& compile_opts,
                       bool force_extra_builtins,
                       std::string_view import_obj_var,
                       std::string_view* mod_var, std::string_view* exports_var,
                       std::vector<fast::Statement*>* out);

std::string_view MakeSafeExportsVar(Builder& b, std::string_view raw_var,
                                    std::vector<fast::Statement*>* out);

// Matches defined Wasm exports in `m1_bytes` against runtime function import
// signatures of `*m2_analysis` by exact `canonical_id` in one epoch.
// Re-analyzes an older `ModuleAnalysis` once on epoch mismatch.
bool MatchWasmProvidersWithEpochCheck(
    std::span<const uint8_t> m1_bytes,
    std::shared_ptr<const wasm::ModuleAnalysis>* m1_analysis,
    std::span<const uint8_t> m2_bytes,
    std::shared_ptr<const wasm::ModuleAnalysis>* m2_analysis,
    std::string_view exports_var_fallback,
    std::vector<CrossLinkWasmProvider>* out, bool* did_reanalyze = nullptr);

// Encodes a minimal spec-valid Wasm module that imports function 0 `"r"."f"`
// with `sig` and exports it as `"f"`.
bool BuildReexportHelperWasm(const wasm::FunctionSigInfo& sig,
                             std::vector<uint8_t>* out);

}  // namespace wasm_drive
}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_DRIVE_HELPERS_H_
