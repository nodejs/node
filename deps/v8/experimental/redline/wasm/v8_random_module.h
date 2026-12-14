// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Wrapper around V8's in-process random WebAssembly module generator.
// This header exposes only standard and Redline types, so callers need no V8
// internal headers.

#ifndef V8_EXPERIMENTAL_REDLINE_WASM_V8_RANDOM_MODULE_H_
#define V8_EXPERIMENTAL_REDLINE_WASM_V8_RANDOM_MODULE_H_

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "experimental/redline/wasm/typing.h"

namespace redline {
namespace wasm {

// Returns true when this build enables `V8_WASM_RANDOM_FUZZERS`.
bool HasV8RandomModuleGenerator();

// Entry points of V8's random WebAssembly module generator.
enum class V8GenEntryPoint : uint8_t {
  kRandom,
  kInitExpressions,
  kDeopt,
  kRevec,
};

// Feature set options for `GenerateRandomWasmModule`.
enum class V8GenOptions : uint8_t {
  kMvp,
  kSimd,
  kWasmGc,
  kAll,
};

// Signature of one WebAssembly function using Redline value types.
struct FunctionSignature {
  std::vector<ValueType> params;
  std::vector<ValueType> results;
};

// One imported or exported WebAssembly function with its signature.
struct FunctionPort {
  std::string module_name;
  std::string name;
  FunctionSignature sig;
};

// Input parameters for `GenerateV8WasmModule`.
struct V8GenRequest {
  V8GenEntryPoint entry_point = V8GenEntryPoint::kRandom;
  V8GenOptions options = V8GenOptions::kAll;
  std::span<const uint8_t> data;
  // Imported JavaScript functions supplied to `V8GenEntryPoint::kRandom`.
  // `GenerateV8WasmModule` rejects non-empty `imports` on other entry points.
  // Parameter and result types support numeric `i32`, `i64`, `f32`, `f64`, and
  // non-shared, non-exact `funcref`, `externref`, `anyref`, `eqref`, `i31ref`,
  // `structref`, and `arrayref`. Empty `module_name` normalizes to `"m"`.
  std::vector<FunctionPort> imports;
};

// Output of `GenerateV8WasmModule`.
struct V8GenModule {
  V8GenEntryPoint entry_point = V8GenEntryPoint::kRandom;
  V8GenOptions options = V8GenOptions::kAll;
  std::vector<uint8_t> bytes;
  // Imported JavaScript functions expected by the module.
  std::vector<FunctionPort> imports;
  // Exported WebAssembly functions for `kRandom`, `kDeopt`, and `kRevec`.
  // `kInitExpressions` leaves `exports` empty and records `g0..gN-1` in
  // `exported_globals` for matching exported functions `f0..fN-1`.
  std::vector<FunctionPort> exports;
  // Exported global names of the module, when the entry point creates them.
  std::vector<std::string> exported_globals;
  // Exported callee and inlinee names from `GenerateWasmModuleForDeopt`.
  std::vector<std::string> deopt_callees;
  std::vector<std::string> deopt_inlinees;
  // True when the module imports `wasm:js-string`, `wasm:text-decoder` and
  // `wasm:text-encoder` builtins.
  bool uses_string_builtins = false;
};

// Generates one WebAssembly module with V8's random module generator.
// Returns false when `V8_WASM_RANDOM_FUZZERS` is off, when inputs fail
// checks, or when V8 returns empty bytes.
bool GenerateV8WasmModule(const V8GenRequest& request, V8GenModule* out);

}  // namespace wasm
}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_WASM_V8_RANDOM_MODULE_H_
