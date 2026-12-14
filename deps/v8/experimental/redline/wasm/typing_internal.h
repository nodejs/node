// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_WASM_TYPING_INTERNAL_H_
#define V8_EXPERIMENTAL_REDLINE_WASM_TYPING_INTERNAL_H_

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "experimental/redline/wasm/typing.h"

namespace redline {
namespace wasm {
namespace detail {

// Decoded header fields for one Type-section entry, cross-checked against V8.
struct DecodedTypeHeader {
  TypeDefKind kind = TypeDefKind::kFunction;
  bool is_final = true;
  bool is_shared = false;
  uint32_t supertype = TypeDefInfo::kNoSupertype;
  bool has_descriptor = false;
  uint32_t descriptor_index = TypeDefInfo::kNoTypeIndex;
  bool is_descriptor = false;
  uint32_t describes_index = TypeDefInfo::kNoTypeIndex;
  uint32_t param_or_field_count = 0;
  uint32_t result_count = 0;
  uint32_t cont_sig_index = TypeDefInfo::kNoTypeIndex;
};

// Parses the Type section into recursive-group records and optional per-type
// headers. Returns false with `*error` set when decoding fails.
bool ScanTypeSectionRecGroups(
    std::span<const uint8_t> wire_bytes,
    const std::vector<SectionInfo>& sections, uint32_t num_types,
    std::vector<RecGroupInfo>* out_groups,
    std::vector<DecodedTypeHeader>* out_headers = nullptr,
    std::string* error = nullptr);

// Forces `TypingManager::Analyze` to report a Type-section scan failure.
// Selftests use this scope to check non-fatal failure counting.
class ScopedForceRecGroupMismatchForTest {
 public:
  ScopedForceRecGroupMismatchForTest();
  ~ScopedForceRecGroupMismatchForTest();

  ScopedForceRecGroupMismatchForTest(
      const ScopedForceRecGroupMismatchForTest&) = delete;
  ScopedForceRecGroupMismatchForTest& operator=(
      const ScopedForceRecGroupMismatchForTest&) = delete;
};

}  // namespace detail
}  // namespace wasm
}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_WASM_TYPING_INTERNAL_H_
