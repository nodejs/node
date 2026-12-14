// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Shared check-and-apply helper for WebAssembly function body edits.
// This header uses only standard and Redline types.

#ifndef V8_EXPERIMENTAL_REDLINE_WASM_BODY_EDIT_H_
#define V8_EXPERIMENTAL_REDLINE_WASM_BODY_EDIT_H_

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "experimental/redline/wasm/typing.h"

namespace redline {
namespace wasm {

// Outcome of checking and applying one byte-range edit to a function body.
enum class BodyEditStatus : uint8_t {
  kApplied,
  kInvalid,
  kStale,
};

struct BodyEditResult {
  BodyEditStatus status = BodyEditStatus::kInvalid;
  std::vector<uint8_t> new_module;
  std::string error;

  bool applied() const { return status == BodyEditStatus::kApplied; }
  bool invalid() const { return status == BodyEditStatus::kInvalid; }
  bool stale() const { return status == BodyEditStatus::kStale; }
};

// Replaces `[edit_offset, edit_offset + edit_length)` (module wire offsets) in
// `function_index` with `replacement`, checks the candidate body with V8
// (re-analyzing `*analysis` at most once if stale), and rewrites the module
// when valid. When `max_body_bytes` is non-zero, rejects candidates whose
// edited body exceeds `max_body_bytes` before calling `CheckFunctionBody`.
// When `extra_i32_locals` is non-zero, appends that many `i32` locals to the
// function header.
BodyEditResult CheckAndApplyBodyEdit(
    std::span<const uint8_t> module_bytes,
    std::shared_ptr<const ModuleAnalysis>* analysis, uint32_t function_index,
    uint32_t edit_offset, uint32_t edit_length,
    std::span<const uint8_t> replacement, bool* reanalyzed = nullptr,
    uint32_t max_body_bytes = 0, uint32_t extra_i32_locals = 0);

// Same as above, but appends arbitrary local types from `extra_locals`.
BodyEditResult CheckAndApplyBodyEdit(
    std::span<const uint8_t> module_bytes,
    std::shared_ptr<const ModuleAnalysis>* analysis, uint32_t function_index,
    uint32_t edit_offset, uint32_t edit_length,
    std::span<const uint8_t> replacement,
    std::span<const ValueType> extra_locals, bool* reanalyzed = nullptr,
    uint32_t max_body_bytes = 0);

}  // namespace wasm
}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_WASM_BODY_EDIT_H_
