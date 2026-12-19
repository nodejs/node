// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Wire-level byte editing and LEB128 helpers for WebAssembly modules.
// This header uses only standard and Redline types.

#ifndef V8_EXPERIMENTAL_REDLINE_WASM_WIRE_EDIT_H_
#define V8_EXPERIMENTAL_REDLINE_WASM_WIRE_EDIT_H_

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "experimental/redline/wasm/typing.h"

namespace redline {
namespace wasm {

// Appends minimal unsigned or signed LEB128 bytes to `out`.
void EncodeU32Leb(uint32_t value, std::vector<uint8_t>* out);
void EncodeU64Leb(uint64_t value, std::vector<uint8_t>* out);
void EncodeI32Leb(int32_t value, std::vector<uint8_t>* out);
void EncodeI64Leb(int64_t value, std::vector<uint8_t>* out);

// Reads one LEB128 integer at `*pos` and advances `*pos`.
// Returns false if the bytes end early or the encoding overflows the type.
bool DecodeU32Leb(std::span<const uint8_t> bytes, size_t* pos, uint32_t* out);
bool DecodeU64Leb(std::span<const uint8_t> bytes, size_t* pos, uint64_t* out);
bool DecodeI32Leb(std::span<const uint8_t> bytes, size_t* pos, int32_t* out);
bool DecodeI64Leb(std::span<const uint8_t> bytes, size_t* pos, int64_t* out);

// Builds edited body bytes for `fn` by replacing `[edit_offset, edit_offset +
// edit_length)` (module wire offsets) with `replacement`. When
// `extra_i32_locals` is nonzero, appends one local declaration group of that
// many `i32` locals and requires `edit_offset >= fn.code_offset`.
// Returns false with `*error` set when the range falls outside `fn`.
bool BuildEditedFunctionBody(std::span<const uint8_t> module_bytes,
                             const FunctionAnalysis& fn, uint32_t edit_offset,
                             uint32_t edit_length,
                             std::span<const uint8_t> replacement,
                             std::vector<uint8_t>* out_body,
                             std::string* error = nullptr,
                             uint32_t extra_i32_locals = 0);

// Same as above, but appends arbitrary defaultable local types from
// `extra_locals` as run-length encoded groups at the end of the declaration
// header.
bool BuildEditedFunctionBody(std::span<const uint8_t> module_bytes,
                             const FunctionAnalysis& fn, uint32_t edit_offset,
                             uint32_t edit_length,
                             std::span<const uint8_t> replacement,
                             std::vector<uint8_t>* out_body,
                             std::span<const ValueType> extra_locals,
                             std::string* error = nullptr);

// Replaces `[edit_offset, edit_offset + edit_length)` (module wire offsets)
// inside `function_index` and returns the new module bytes in `*out_module`.
// When `extra_i32_locals` is nonzero, appends that many `i32` locals to the
// function's local declaration header. Updates both the function body size
// LEB128 and the code section size LEB128.
// Returns false with `*error` set when the inputs do not match `analysis`.
bool ReplaceFunctionBodyRange(
    std::span<const uint8_t> module_bytes, const ModuleAnalysis& analysis,
    uint32_t function_index, uint32_t edit_offset, uint32_t edit_length,
    std::span<const uint8_t> replacement, std::vector<uint8_t>* out_module,
    std::string* error = nullptr, uint32_t extra_i32_locals = 0);

// Same as above, but appends `extra_locals` to the function's local
// declaration header.
bool ReplaceFunctionBodyRange(
    std::span<const uint8_t> module_bytes, const ModuleAnalysis& analysis,
    uint32_t function_index, uint32_t edit_offset, uint32_t edit_length,
    std::span<const uint8_t> replacement, std::vector<uint8_t>* out_module,
    std::span<const ValueType> extra_locals, std::string* error = nullptr);

// Replaces the full body of each defined function in `function_indices` with
// `replacement` in one pass over the code section. Updates body size LEB128s
// and the code section size LEB128. Returns false with `*error` set when the
// inputs do not match `analysis`.
bool ReplaceFunctionBodies(std::span<const uint8_t> module_bytes,
                           const ModuleAnalysis& analysis,
                           std::span<const uint32_t> function_indices,
                           std::span<const uint8_t> replacement,
                           std::vector<uint8_t>* out_module,
                           std::string* error = nullptr);

// Removes section `section_index` from `module_bytes` (using
// `analysis.sections`) and writes the resulting module bytes to `*out_module`.
// Returns false with `*error` set when the inputs do not match `analysis`.
bool RemoveSection(std::span<const uint8_t> module_bytes,
                   const ModuleAnalysis& analysis, size_t section_index,
                   std::vector<uint8_t>* out_module,
                   std::string* error = nullptr);

}  // namespace wasm
}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_WASM_WIRE_EDIT_H_
