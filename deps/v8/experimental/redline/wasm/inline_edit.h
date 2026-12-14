// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Helpers that append inline-candidate functions and companion Wasm-to-JS
// modules for JS-Wasm inlining. This header uses only standard and Redline
// types.

#ifndef V8_EXPERIMENTAL_REDLINE_WASM_INLINE_EDIT_H_
#define V8_EXPERIMENTAL_REDLINE_WASM_INLINE_EDIT_H_

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "experimental/redline/core/random.h"
#include "experimental/redline/wasm/module_edit.h"
#include "experimental/redline/wasm/typing.h"

namespace redline {
namespace wasm {

// Categories of inline-targeted Wasm exports built by
// `BuildInlineCandidateEdit`.
enum class InlineCandidateKind : uint8_t {
  kTfGcStruct,
  kTfGcArray,
  kTlArithConv,
  kTlI31Gc,
  kBoundarySize,
  kBoundaryOp,
  kBoundarySig,
};

// Bounds that control generated inline-candidate bodies and limits.
struct InlineEditTunables {
  int max_types = 256;
  int max_globals = 128;
  int max_defined_functions = 64;
  int max_exports = 128;
  int max_module_bytes = 65536;
  int max_inline_body_bytes = 30;
  int boundary_near_extra_bytes = 8;
  int boundary_large_bytes = 520;
  int min_suite_room = 2;
  int array_producer_min_room = 5;
};

// Metadata that describes one appended inline-candidate function.
struct InlineCandidateSpec {
  InlineCandidateKind kind = InlineCandidateKind::kTfGcStruct;
  std::string export_name;
  std::vector<ValueType> params;
  std::vector<ValueType> results;
  uint32_t body_bytes = 0;
  std::string tag;
};

// Output of `AppendInlineCandidateSuite` with edited bytes and export names.
struct InlineSuiteResult {
  std::vector<uint8_t> bytes;
  std::string gc_producer_export;
  std::string gc_arr_producer_export;
  std::string tf_struct_export;
  std::string tf_array_export;
  std::string tl_arith_export;
  std::string tl_i31_export;
  std::vector<std::string> boundary_exports;
};

// Appends one inline-candidate or boundary exported function to `*plan` with
// its needed types and global. Returns false when module bounds block the edit.
bool BuildInlineCandidateEdit(const ModuleAnalysis& analysis, Random& r,
                              const InlineEditTunables& cfg,
                              ModuleEditPlan* plan, std::string* detail,
                              InlineCandidateSpec* spec_out = nullptr);

// Appends a coordinated inline-candidate export suite to `module_bytes` and
// checks the result with `AnalyzeModule`. Returns false when bounds block
// all appends or the check fails.
bool AppendInlineCandidateSuite(std::span<const uint8_t> module_bytes,
                                const ModuleAnalysis& analysis, Random& r,
                                const InlineEditTunables& cfg,
                                InlineSuiteResult* out);

// Builds a compact module that imports JS Math, Number, String, DataView and
// FastCAPI functions to exercise Wasm-to-JS well-known import inlining.
std::vector<uint8_t> BuildWellKnownImportsModule();

// Builds an optional `stringref` module that imports `parseFloat` and
// `String.prototype.toLowerCase` for V8 runs with stringref enabled.
std::vector<uint8_t> BuildStringRefWkiModule();

// Builds a module that exercises `fromCharCodeArray`, `array.new_elem`, extra
// `Math`, and `DataView` WKIs under standard staging flags.
std::vector<uint8_t> BuildExtWellKnownImportsModule();

// Builds a module that exercises `wasm:js-prototypes` (`configureAll`).
std::vector<uint8_t> BuildJsPrototypesModule();

}  // namespace wasm
}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_WASM_INLINE_EDIT_H_
