// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/wasm/body_edit.h"

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "experimental/redline/wasm/wire_edit.h"

namespace redline {
namespace wasm {

BodyEditResult CheckAndApplyBodyEdit(
    std::span<const uint8_t> module_bytes,
    std::shared_ptr<const ModuleAnalysis>* analysis, uint32_t function_index,
    uint32_t edit_offset, uint32_t edit_length,
    std::span<const uint8_t> replacement,
    std::span<const ValueType> extra_locals, bool* reanalyzed,
    uint32_t max_body_bytes) {
  BodyEditResult out;
  if (analysis == nullptr || *analysis == nullptr) {
    out.error = "missing module analysis";
    return out;
  }
  const FunctionAnalysis* fn = (*analysis)->FindDefinedFunction(function_index);
  if (fn == nullptr) {
    out.error = "function index not found in module analysis";
    return out;
  }

  std::vector<uint8_t> candidate_body;
  if (!BuildEditedFunctionBody(module_bytes, *fn, edit_offset, edit_length,
                               replacement, &candidate_body, extra_locals,
                               &out.error)) {
    return out;
  }
  if (max_body_bytes > 0 && candidate_body.size() > max_body_bytes) {
    out.error = "edited function body exceeds size cap";
    return out;
  }

  BodyCheckResult check =
      CheckFunctionBody(**analysis, function_index, candidate_body);
  if (check.stale()) {
    if (reanalyzed != nullptr && *reanalyzed) {
      out.status = BodyEditStatus::kStale;
      out.error = std::move(check.error);
      return out;
    }
    if (reanalyzed != nullptr) {
      *reanalyzed = true;
    }
    std::shared_ptr<const ModuleAnalysis> fresh =
        AnalyzeModule(module_bytes, &out.error);
    if (fresh == nullptr) {
      out.status = BodyEditStatus::kStale;
      return out;
    }
    *analysis = std::move(fresh);
    check = CheckFunctionBody(**analysis, function_index, candidate_body);
    if (check.stale()) {
      out.status = BodyEditStatus::kStale;
      out.error = std::move(check.error);
      return out;
    }
  }
  if (!check.ok()) {
    out.status = BodyEditStatus::kInvalid;
    out.error = std::move(check.error);
    return out;
  }

  if (!ReplaceFunctionBodyRange(module_bytes, **analysis, function_index,
                                edit_offset, edit_length, replacement,
                                &out.new_module, extra_locals, &out.error)) {
    out.status = BodyEditStatus::kInvalid;
    return out;
  }
  out.status = BodyEditStatus::kApplied;
  return out;
}

BodyEditResult CheckAndApplyBodyEdit(
    std::span<const uint8_t> module_bytes,
    std::shared_ptr<const ModuleAnalysis>* analysis, uint32_t function_index,
    uint32_t edit_offset, uint32_t edit_length,
    std::span<const uint8_t> replacement, bool* reanalyzed,
    uint32_t max_body_bytes, uint32_t extra_i32_locals) {
  std::vector<ValueType> extra_locals(extra_i32_locals, ValueType::I32());
  return CheckAndApplyBodyEdit(module_bytes, analysis, function_index,
                               edit_offset, edit_length, replacement,
                               extra_locals, reanalyzed, max_body_bytes);
}

}  // namespace wasm
}  // namespace redline
