// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Append-only section rewriting for WebAssembly modules. This header uses only
// standard and Redline types.

#ifndef V8_EXPERIMENTAL_REDLINE_WASM_MODULE_EDIT_H_
#define V8_EXPERIMENTAL_REDLINE_WASM_MODULE_EDIT_H_

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "experimental/redline/wasm/typing.h"

namespace redline {
namespace wasm {

// Standard WebAssembly section ID bytes.
inline constexpr uint8_t kSectionCustom = 0;
inline constexpr uint8_t kSectionType = 1;
inline constexpr uint8_t kSectionImport = 2;
inline constexpr uint8_t kSectionFunction = 3;
inline constexpr uint8_t kSectionTable = 4;
inline constexpr uint8_t kSectionMemory = 5;
inline constexpr uint8_t kSectionGlobal = 6;
inline constexpr uint8_t kSectionExport = 7;
inline constexpr uint8_t kSectionStart = 8;
inline constexpr uint8_t kSectionElement = 9;
inline constexpr uint8_t kSectionCode = 10;
inline constexpr uint8_t kSectionData = 11;
inline constexpr uint8_t kSectionDataCount = 12;
inline constexpr uint8_t kSectionTag = 13;
inline constexpr uint8_t kSectionStringRef = 14;

// One append operation on a vector-encoded standard section.
struct VectorSectionAppend {
  uint8_t section_id = 0;
  // Number of top-level entries to add to the section's leading count LEB128.
  uint32_t added_count = 0;
  // Encoded entry bytes to append at the end of the section payload.
  std::vector<uint8_t> added_bytes;
};

// A batch of section edits applied atomically to one module.
struct SectionReplace {
  uint8_t section_id = 0;
  std::vector<uint8_t> new_payload;
};

struct CustomSectionInsert {
  std::string name;
  std::vector<uint8_t> payload;
  bool before_code = false;
};

struct ModuleEditPlan {
  std::vector<VectorSectionAppend> appends;
  std::vector<SectionReplace> replacements;
  std::vector<uint8_t> removals;
  // Appends UTF-8 / WTF-8 string literals to `kSectionStringRef`, creating
  // the section before `kSectionGlobal` when absent.
  std::vector<std::string> stringref_appends;
  // Inserts named custom sections before `kSectionCode` (`before_code = true`)
  // or after trailing sections (`before_code = false`).
  std::vector<CustomSectionInsert> custom_sections;
  // When true, inserts `kSectionDataCount` before `kSectionCode` if absent
  // (using the post-edit data segment count). Existing `kSectionDataCount`
  // sections always update when `kSectionData` grows.
  bool ensure_data_count = false;
};

// Applies `plan` to `module_bytes` and writes the new wire bytes to
// `*out_module`. Preserves all existing indices, custom sections and canonical
// section ordering. Returns false with `*error` set when inputs are invalid.
bool ApplyModuleSectionEdits(std::span<const uint8_t> module_bytes,
                             const ModuleAnalysis& analysis,
                             const ModuleEditPlan& plan,
                             std::vector<uint8_t>* out_module,
                             std::string* error = nullptr);

// Convenience wrapper replacing the payload of one existing standard section.
bool ReplaceSectionPayload(std::span<const uint8_t> module_bytes,
                           const ModuleAnalysis& analysis, uint8_t section_id,
                           std::span<const uint8_t> new_payload,
                           std::vector<uint8_t>* out_module,
                           std::string* error = nullptr);

// Rewrites the declared type of non-parameter local `local_index` in
// `function_index` inside its `Code` local declarations header, splitting
// run-length local groups when needed while keeping untouched locals intact.
bool EditFunctionLocalDecl(std::span<const uint8_t> module_bytes,
                           const ModuleAnalysis& analysis,
                           uint32_t function_index, uint32_t local_index,
                           ValueType new_type, std::vector<uint8_t>* out_module,
                           std::string* error = nullptr);

// Decoded form of one type definition in `kSectionType`.
struct ParsedTypeEntry {
  bool has_subtype_prefix = false;
  bool is_final = true;
  bool has_supertype = false;
  uint32_t supertype = 0;
  bool is_shared = false;
  bool has_describes = false;
  uint32_t describes = 0;
  bool has_descriptor = false;
  uint32_t descriptor = 0;

  TypeDefKind kind = TypeDefKind::kFunction;
  std::vector<ValueType> params;
  std::vector<ValueType> results;
  // Struct fields, or a 1-element vector holding the array element type.
  std::vector<ValueType> fields;
  std::vector<bool> field_mutability;
  // Raw base encoding (from base kind opcode onward) for continuation types.
  bool is_raw_base = false;
  std::vector<uint8_t> raw_base_bytes;
};

// Decoded form of one recursion group (or singleton type shorthand) in
// `kSectionType`.
struct ParsedRecGroup {
  bool explicit_rec = false;
  std::vector<ParsedTypeEntry> types;
};

struct ParsedTypeSection {
  std::vector<ParsedRecGroup> groups;
};

bool ParseTypeSection(std::span<const uint8_t> payload, ParsedTypeSection* out,
                      std::string* error = nullptr);
bool EncodeRecGroup(const ParsedRecGroup& group, std::vector<uint8_t>* out,
                    std::string* error = nullptr);
bool EncodeTypeSection(const ParsedTypeSection& sec,
                       std::vector<uint8_t>* out_payload,
                       std::string* error = nullptr);

// Decoded form of one defined global in `kSectionGlobal`.
struct ParsedGlobalEntry {
  ValueType type;
  bool mut = false;
  bool shared = false;
  std::vector<uint8_t> init_expr;
};

bool ParseGlobalSection(std::span<const uint8_t> payload,
                        std::vector<ParsedGlobalEntry>* out,
                        std::string* error = nullptr);
bool EncodeGlobalSection(std::span<const ParsedGlobalEntry> entries,
                         std::vector<uint8_t>* out_payload,
                         std::string* error = nullptr);

// Decoded form of one defined table in `kSectionTable`.
struct ParsedTableEntry {
  bool has_initializer = false;
  ValueType elem_type;
  bool has_maximum = false;
  bool shared = false;
  bool is_64bit = false;
  uint64_t initial = 0;
  uint64_t maximum = 0;
  std::vector<uint8_t> init_expr;
};

bool ParseTableSection(std::span<const uint8_t> payload,
                       std::vector<ParsedTableEntry>* out,
                       std::string* error = nullptr);
bool EncodeTableSection(std::span<const ParsedTableEntry> entries,
                        std::vector<uint8_t>* out_payload,
                        std::string* error = nullptr);

// Decoded form of one defined memory in `kSectionMemory`.
struct ParsedMemoryEntry {
  bool has_maximum = false;
  bool is_shared = false;
  bool is_64bit = false;
  uint64_t initial = 0;
  uint64_t maximum = 0;
};

bool ParseMemorySection(std::span<const uint8_t> payload,
                        std::vector<ParsedMemoryEntry>* out,
                        std::string* error = nullptr);
bool EncodeMemorySection(std::span<const ParsedMemoryEntry> entries,
                         std::vector<uint8_t>* out_payload,
                         std::string* error = nullptr);

// Computes the minimum number of leading defined functions that static module
// and body references require.
uint32_t MinKeptDefinedFunctions(std::span<const uint8_t> module_bytes,
                                 const ModuleAnalysis& analysis);

// Keeps only the first `keep_defined_count` defined functions in the function
// and code sections, or removes both sections when `keep_defined_count` is 0.
bool TruncateDefinedFunctions(std::span<const uint8_t> module_bytes,
                              const ModuleAnalysis& analysis,
                              uint32_t keep_defined_count,
                              std::vector<uint8_t>* out_module,
                              std::string* error = nullptr);

// Computes the minimum number of leading defined globals that static module
// and body references require.
uint32_t MinKeptDefinedGlobals(std::span<const uint8_t> module_bytes,
                               const ModuleAnalysis& analysis);

// Keeps only the first `keep_defined_count` defined globals in the global
// section, or removes the global section when `keep_defined_count` is 0.
bool TruncateDefinedGlobals(std::span<const uint8_t> module_bytes,
                            const ModuleAnalysis& analysis,
                            uint32_t keep_defined_count,
                            std::vector<uint8_t>* out_module,
                            std::string* error = nullptr);

// Computes the minimum number of leading type recursion groups that static
// module, type, and body references require.
uint32_t MinKeptTypeRecGroups(std::span<const uint8_t> module_bytes,
                              const ModuleAnalysis& analysis);

// Keeps only the first `keep_group_count` recursion groups in the type section,
// or removes the type section when `keep_group_count` is 0.
bool TruncateTypeRecGroups(std::span<const uint8_t> module_bytes,
                           const ModuleAnalysis& analysis,
                           uint32_t keep_group_count,
                           std::vector<uint8_t>* out_module,
                           std::string* error = nullptr);

}  // namespace wasm
}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_WASM_MODULE_EDIT_H_
