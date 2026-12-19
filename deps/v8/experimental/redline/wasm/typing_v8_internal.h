// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_WASM_TYPING_V8_INTERNAL_H_
#define V8_EXPERIMENTAL_REDLINE_WASM_TYPING_V8_INTERNAL_H_

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "experimental/redline/wasm/typing_internal.h"
#include "src/base/vector.h"
#include "src/wasm/wasm-module.h"

namespace redline {
namespace wasm {
namespace detail {

// Returns the byte length of the opcode starting at `pc`.
uint32_t OpcodePrefixLen(const uint8_t* pc, const uint8_t* end);

// Decodes a single `u32` immediate from `inst` into `*out`.
bool DecodeSingleU32Imm(v8::base::Vector<const uint8_t> wire_bytes,
                        const InstructionRecord& inst, uint32_t* out);

// Populates branch, pop-count, and loop metadata for every defined function.
void AnalyzeModuleLoopControl(v8::base::Vector<const uint8_t> wire_bytes,
                              const v8::internal::wasm::WasmModule& v8_module,
                              ModuleAnalysis* out);

// Builds the static call graph, reachability sets, and known table writes.
void AnalyzeCallGraphAndTableWrites(
    v8::base::Vector<const uint8_t> wire_bytes,
    const v8::internal::wasm::WasmModule& v8_module, ModuleAnalysis* out);

// Checks that scanned Type-section headers match V8's decoded module.
bool VerifyRecGroupsMatchV8Module(
    const v8::internal::wasm::WasmModule& v8_module,
    const std::vector<DecodedTypeHeader>& headers, std::string* error);

// Classifies a `wasm:` builtin import by module, field, and signature.
BuiltinImportKind ClassifyBuiltinImport(
    const v8::internal::wasm::WasmModule& v8_module,
    std::string_view module_name, std::string_view field_name,
    uint32_t func_index);

}  // namespace detail
}  // namespace wasm
}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_WASM_TYPING_V8_INTERNAL_H_
