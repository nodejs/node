// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/mutators/wasm_module_edit.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/mutators/wasm_module_edit_gaps.h"
#include "experimental/redline/wasm/module_edit.h"
#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/values.h"

namespace redline {

namespace {

using fast::Node;
using fast::WasmBytesLiteral;
using wasm::ModuleAnalysis;
using wasm::ModuleEditPlan;

constexpr size_t kWasmHeaderSize = 8;

REDLINE_TUNABLE(kMaxAttempts, "mutators.WasmModuleEdit.max_attempts", 8, 1, 32,
                "most candidate edits that WasmModuleEdit checks per call");
REDLINE_TUNABLE(kMaxModuleBytes, "mutators.WasmModuleEdit.max_module_bytes",
                65536, 256, 262144,
                "largest module size in bytes that WasmModuleEdit produces");
REDLINE_TUNABLE(kMaxTypes, "mutators.WasmModuleEdit.max_types", 256, 4, 4096,
                "most types in a module before type appends stop");
REDLINE_TUNABLE(kMaxGlobals, "mutators.WasmModuleEdit.max_globals", 128, 1,
                2048, "most globals in a module before global appends stop");
REDLINE_TUNABLE(kMaxDefinedFunctions,
                "mutators.WasmModuleEdit.max_defined_functions", 64, 1, 1024,
                "most defined functions before function appends stop");
REDLINE_TUNABLE(kMaxElemSegments, "mutators.WasmModuleEdit.max_elem_segments",
                64, 1, 1024,
                "most element segments before element appends stop");
REDLINE_TUNABLE(kMaxDataSegments, "mutators.WasmModuleEdit.max_data_segments",
                64, 1, 1024, "most data segments before data appends stop");
REDLINE_TUNABLE(kMaxTags, "mutators.WasmModuleEdit.max_tags", 32, 1, 512,
                "most tags in a module before tag appends stop");
REDLINE_TUNABLE(kMaxExports, "mutators.WasmModuleEdit.max_exports", 128, 1,
                2048, "most exports in a module before export appends stop");
REDLINE_TUNABLE(kCustomSectionWeight,
                "mutators.WasmModuleEdit.custom_section_weight", 0.0, 0.0,
                100.0,
                "weight of valid custom metadata section edits in "
                "WasmModuleEdit");
REDLINE_TUNABLE(kStringRefWeight, "mutators.WasmModuleEdit.stringref_weight",
                0.0, 0.0, 100.0,
                "weight of stringref section and helper edits in "
                "WasmModuleEdit");
REDLINE_TUNABLE(kSubtypeGapWeight, "mutators.WasmModuleEdit.subtype_gap_weight",
                0.0, 0.0, 100.0,
                "weight of subtyping, legacy EH, and GC const edits in "
                "WasmModuleEdit");

enum class EditKind : uint8_t {
  kCustomSectionGap = 0,
  kStringRefGap = 1,
  kSubtypeGap = 2,
};

}  // namespace

WasmModuleEditMutator::WasmModuleEditMutator()
    : Mutator("WasmModuleEdit",
              "append and in-place structural edits to one WasmBytesLiteral", 0,
              false) {}

bool WasmModuleEditMutator::Mutate(Builder& b, MutationContext& ctx) {
  const std::array<double, 3> raw_weights = {
      kCustomSectionWeight(),
      kStringRefWeight(),
      kSubtypeGapWeight(),
  };
  std::vector<double> active_weights(3, 0.0);
  double total = 0.0;
  for (size_t i = 0; i < 3; ++i) {
    if (raw_weights[i] > 0.0) {
      active_weights[i] = raw_weights[i];
      total += raw_weights[i];
    }
  }
  if (total <= 0.0) {
    return false;
  }

  std::vector<Node*> candidates = b.Collect([](Node* n) {
    return n->Is<WasmBytesLiteral>() &&
           n->Cast<WasmBytesLiteral>()->bytes.size() >= kWasmHeaderSize;
  });
  if (candidates.empty()) {
    return false;
  }
  const size_t max_bytes = static_cast<size_t>(kMaxModuleBytes.AsInt());
  Random& r = b.rng();
  auto* target =
      candidates[r.Index(candidates.size())]->Cast<WasmBytesLiteral>();
  if (target->bytes.size() > max_bytes) {
    return false;
  }
  std::shared_ptr<const ModuleAnalysis> analysis =
      wasm::AnalyzeModule(target->bytes);
  if (analysis == nullptr) {
    return false;
  }

  const std::vector<double>& numbers = wasm::InterestingNumbers(ctx.env);
  const int max_attempts = kMaxAttempts.AsInt();
  const std::span<const uint8_t> wire_bytes(target->bytes);
  for (int attempt = 0; attempt < max_attempts; ++attempt) {
    const EditKind kind = static_cast<EditKind>(r.Weighted(active_weights));
    ModuleEditPlan plan;
    std::string detail;
    const wasm_module_edit::GapEditLimits limits{
        kMaxTypes.AsInt(),
        kMaxGlobals.AsInt(),
        kMaxDefinedFunctions.AsInt(),
        kMaxElemSegments.AsInt(),
        kMaxDataSegments.AsInt(),
        kMaxTags.AsInt(),
        kMaxExports.AsInt(),
    };
    bool built = false;
    if (kind == EditKind::kCustomSectionGap) {
      built = wasm_module_edit::BuildCustomSectionGapEdit(*analysis, limits, r,
                                                          &plan, &detail);
    } else if (kind == EditKind::kStringRefGap) {
      built = wasm_module_edit::BuildStringRefGapEdit(*analysis, limits, r,
                                                      &plan, &detail);
    } else {
      built = wasm_module_edit::BuildSubtypeAndFeatureGapEdit(
          *analysis, limits, r, numbers, &plan, &detail);
    }
    if (!built) {
      continue;
    }
    if (plan.appends.empty() && plan.replacements.empty() &&
        plan.stringref_appends.empty() && plan.custom_sections.empty()) {
      continue;
    }
    std::vector<uint8_t> new_module;
    if (!wasm::ApplyModuleSectionEdits(wire_bytes, *analysis, plan,
                                       &new_module)) {
      continue;
    }
    if (new_module.size() > max_bytes || new_module == target->bytes) {
      continue;
    }
    std::string analyze_err;
    if (wasm::AnalyzeModule(new_module, &analyze_err) == nullptr) {
      continue;
    }
    target->bytes = std::move(new_module);
    ctx.detail = std::move(detail);
    return true;
  }
  return false;
}

}  // namespace redline
