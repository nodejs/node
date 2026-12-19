// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Valid WebAssembly module edits for decoder, subtyping, stringref, and
// metadata custom-section coverage gaps.

#ifndef V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_MODULE_EDIT_GAPS_H_
#define V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_MODULE_EDIT_GAPS_H_

#include <cstdint>
#include <span>
#include <string>

#include "experimental/redline/core/random.h"
#include "experimental/redline/wasm/module_edit.h"
#include "experimental/redline/wasm/typing.h"

namespace redline {
namespace wasm_module_edit {

// Limits shared between `WasmModuleEdit` and gap builders.
struct GapEditLimits {
  int max_types = 256;
  int max_globals = 128;
  int max_defined_functions = 64;
  int max_elem_segments = 64;
  int max_data_segments = 64;
  int max_tags = 32;
  int max_exports = 128;
};

// Appends valid custom metadata sections (`metadata.code.branch_hint`, `name`,
// `sourceMappingURL`, `external_debug_info`, `build_id`, `.debug_info`).
bool BuildCustomSectionGapEdit(const wasm::ModuleAnalysis& analysis,
                               const GapEditLimits& limits, Random& rng,
                               wasm::ModuleEditPlan* plan, std::string* detail);

// Appends UTF-8/WTF-8 literals to `kSectionStringRef`, `string.const` globals,
// and exported `stringref` helper functions.
bool BuildStringRefGapEdit(const wasm::ModuleAnalysis& analysis,
                           const GapEditLimits& limits, Random& rng,
                           wasm::ModuleEditPlan* plan, std::string* detail);

// Appends valid covariant/contravariant subtypes, descriptor const globals,
// exported legacy `try`/`delegate`/`rethrow` functions, and GC/numeric helpers.
bool BuildSubtypeAndFeatureGapEdit(const wasm::ModuleAnalysis& analysis,
                                   const GapEditLimits& limits, Random& rng,
                                   std::span<const double> numbers,
                                   wasm::ModuleEditPlan* plan,
                                   std::string* detail);

}  // namespace wasm_module_edit
}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_MODULE_EDIT_GAPS_H_
