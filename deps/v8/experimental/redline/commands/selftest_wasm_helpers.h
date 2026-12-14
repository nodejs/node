// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_HELPERS_H_
#define V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_HELPERS_H_

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace redline {

class Program;

namespace fast {
struct Node;
class Tree;
struct WasmBytesLiteral;
}  // namespace fast

// Restores tunable values saved via `Set` when the scope ends.
class ScopedTunableRestore {
 public:
  ScopedTunableRestore() = default;
  ~ScopedTunableRestore();

  bool Set(std::string_view name, double value, std::string* error = nullptr);

 private:
  std::vector<std::pair<std::string, double>> saved_;
};

// Returns the 8-byte WebAssembly header with magic and version 1.
std::vector<uint8_t> BuildWasmModuleHeader();

// Appends one section with `id` and `payload` to `out`.
void AppendWasmSection(std::vector<uint8_t>* out, uint8_t id,
                       std::span<const uint8_t> payload);
inline void AppendWasmSection(std::vector<uint8_t>* out, uint8_t id,
                              std::initializer_list<uint8_t> payload) {
  AppendWasmSection(out, id, std::span<const uint8_t>(payload));
}

// Appends a U32 LEB size prefix and `raw_body` bytes to `code_payload`.
void AppendWasmCodeBody(std::vector<uint8_t>* code_payload,
                        std::span<const uint8_t> raw_body);
inline void AppendWasmCodeBody(std::vector<uint8_t>* code_payload,
                               std::initializer_list<uint8_t> raw_body) {
  AppendWasmCodeBody(code_payload, std::span<const uint8_t>(raw_body));
}

// Builds a 1-function module with type `func_type` and body `raw_body`.
std::vector<uint8_t> BuildSingleFuncWasmModule(
    std::span<const uint8_t> func_type, std::span<const uint8_t> raw_body);
inline std::vector<uint8_t> BuildSingleFuncWasmModule(
    std::initializer_list<uint8_t> func_type,
    std::initializer_list<uint8_t> raw_body) {
  return BuildSingleFuncWasmModule(std::span<const uint8_t>(func_type),
                                   std::span<const uint8_t>(raw_body));
}
inline std::vector<uint8_t> BuildSingleFuncWasmModule(
    std::initializer_list<uint8_t> func_type,
    std::span<const uint8_t> raw_body) {
  return BuildSingleFuncWasmModule(std::span<const uint8_t>(func_type),
                                   raw_body);
}

// Builds a damaged Wasm module that fails `AnalyzeModule`.
std::vector<uint8_t> BuildDamagedWasmModule();

// Builds a 1-function `() -> i32` module that contains an unreachable gap.
std::vector<uint8_t> BuildUnreachableGapI32Module();

// Builds a 1-function `() -> i32` module with nested loops at depth 0, 1,
// and 2.
std::vector<uint8_t> BuildNestedLoopI32Module();

// Appends comma-separated decimal bytes from `bytes` to `out`.
void AppendCommaSeparatedBytes(std::span<const uint8_t> bytes,
                               std::string_view separator, std::string* out);

// Formats a JavaScript statement `const <var_name> = new Uint8Array([...]);\n`.
std::string FormatWasmBytesProgram(std::span<const uint8_t> bytes,
                                   std::string_view var_name = "bytes",
                                   std::string_view separator = ",");

// Parses `source` as a JavaScript `Program` with origin `"selftest"`.
std::shared_ptr<Program> ParseSelftestProgram(std::string_view source,
                                              std::string* err = nullptr);

// Wraps `bytes` in `FormatWasmBytesProgram` and parses the result.
std::shared_ptr<Program> WrapWasmBytesProgram(std::span<const uint8_t> bytes);

// Returns the first `WasmBytesLiteral` in `tree`, or `nullptr`.
const fast::WasmBytesLiteral* FindFirstWasmLiteral(fast::Tree* tree);

// Returns the number of `WasmBytesLiteral` nodes in `tree`.
size_t CountWasmLiterals(fast::Tree* tree);

// Extracts all `WasmBytesLiteral` byte vectors under `root` or from `source`.
std::vector<std::vector<uint8_t>> ExtractWasmModules(fast::Node* root);
std::vector<std::vector<uint8_t>> ExtractWasmModules(const std::string& source);

// Formats opcode names from `required` that are absent from `seen`.
std::string FormatMissingOpcodes(std::span<const uint32_t> required,
                                 const std::unordered_set<uint32_t>& seen);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_COMMANDS_SELFTEST_WASM_HELPERS_H_
