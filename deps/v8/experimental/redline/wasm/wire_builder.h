// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Wire-level WebAssembly bytecode and section builders.
// This header uses only standard and Redline types.

#ifndef V8_EXPERIMENTAL_REDLINE_WASM_WIRE_BUILDER_H_
#define V8_EXPERIMENTAL_REDLINE_WASM_WIRE_BUILDER_H_

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "experimental/redline/core/random.h"
#include "experimental/redline/wasm/typing.h"

namespace redline {
namespace wasm {

// WebAssembly binary header (`\0asm` version 1).
inline constexpr std::array<uint8_t, 8> kWasmModuleHeaderBytes = {
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};

// Type section definition and modifier bytes from `src/wasm/wasm-constants.h`.
inline constexpr uint8_t kTypeCodeFunc = 0x60;
inline constexpr uint8_t kTypeCodeStruct = 0x5f;
inline constexpr uint8_t kTypeCodeArray = 0x5e;
inline constexpr uint8_t kTypeCodeCont = 0x5d;
inline constexpr uint8_t kTypeCodeShared = 0x65;
inline constexpr uint8_t kTypeCodeSub = 0x50;
inline constexpr uint8_t kTypeCodeSubFinal = 0x4f;
inline constexpr uint8_t kTypeCodeRec = 0x4e;
inline constexpr uint8_t kTypeCodeDescriptor = 0x4d;
inline constexpr uint8_t kTypeCodeDescribes = 0x4c;
inline constexpr uint8_t kTableWithInitCode = 0x40;

// External kind bytes for import, export, and element sections.
inline constexpr uint8_t kExternalFunction = 0x00;
inline constexpr uint8_t kExternalTable = 0x01;
inline constexpr uint8_t kExternalMemory = 0x02;
inline constexpr uint8_t kExternalGlobal = 0x03;
inline constexpr uint8_t kExternalTag = 0x04;

// Appends `bytes` to `out`.
void AppendBytes(std::span<const uint8_t> bytes, std::vector<uint8_t>* out);

// Appends encoded opcode `opcode` to `out`.
void AppendOp(uint32_t opcode, std::vector<uint8_t>* out);

// Appends `end` (`0x0b`) to `out`.
void AppendEnd(std::vector<uint8_t>* out);

// Appends scalar or vector constant instructions to `out`.
void AppendI32Const(int32_t value, std::vector<uint8_t>* out);
void AppendI64Const(int64_t value, std::vector<uint8_t>* out);
void AppendF32Const(float value, std::vector<uint8_t>* out);
void AppendF64Const(double value, std::vector<uint8_t>* out);
void AppendZeroV128Const(std::vector<uint8_t>* out);
void AppendV128Const(Random& rng, std::span<const double> numbers,
                     std::vector<uint8_t>* out);
void AppendV128ConstI64Pair(Random& rng, std::span<const double> numbers,
                            std::vector<uint8_t>* out);

// Appends a memory instruction and its `memarg` immediate to `out`.
void AppendMemArgOpcode(uint32_t opcode, uint32_t align_log2,
                        uint32_t mem_index, uint64_t offset,
                        std::vector<uint8_t>* out);

// Appends a length-prefixed UTF-8 name or export entry to `out`.
void EncodeUtf8Name(std::string_view name, std::vector<uint8_t>* out);
void EncodeExportEntry(std::string_view name, uint8_t kind, uint32_t index,
                       std::vector<uint8_t>* out);

// Appends Wasm section limits flags and bounds to `out`.
void EncodeLimits(bool has_maximum, bool is_shared, bool is_64bit,
                  uint64_t initial, uint64_t maximum,
                  std::vector<uint8_t>* out);
void AppendLimits(uint64_t initial, std::optional<uint64_t> maximum,
                  bool is_64bit, bool is_shared, std::vector<uint8_t>* out);

// Appends encoded function, struct, or code-body entries to `out`.
bool EncodeFuncTypeBody(std::span<const ValueType> params,
                        std::span<const ValueType> results,
                        std::vector<uint8_t>* out, bool allow_extended = false);
bool EncodeStructTypeBody(std::span<const StructFieldInfo> fields,
                          std::vector<uint8_t>* out,
                          bool allow_extended = false);
bool EncodeCodeEntry(std::span<const ValueType> locals,
                     std::span<const uint8_t> code,
                     std::vector<uint8_t>* out_entry,
                     bool allow_extended = false);

// Appends a Wasm section header and payload to `mod`.
void AppendSection(uint8_t id, std::span<const uint8_t> payload,
                   std::vector<uint8_t>* mod);

// Appends a counted vector section to `out` when `count` is nonzero.
void AppendCountedSection(uint8_t section_id, uint32_t count,
                          std::span<const uint8_t> body,
                          std::vector<uint8_t>* out);

}  // namespace wasm
}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_WASM_WIRE_BUILDER_H_
