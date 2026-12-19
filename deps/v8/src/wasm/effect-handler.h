// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_WASM_EFFECT_HANDLER_H_
#define V8_WASM_EFFECT_HANDLER_H_

#include <cstdint>

#include "src/base/bit-field.h"

#if V8_ENABLE_WEBASSEMBLY
#include "src/wasm/value-type.h"
#include "src/wasm/wasm-constants.h"
#include "src/wasm/wasm-limits.h"
#endif  // V8_ENABLE_WEBASSEMBLY

namespace v8 {
namespace internal {
namespace wasm {

struct EffectHandlerTagIndex {
  enum class TagOrigin : uint8_t { kDefined, kImported };

  using IsSwitchField = base::BitField<bool, 0, 1>;
  using IsLastField = IsSwitchField::Next<bool, 1>;
  // True iff tag_index < module->num_imported_tags; optimization hint so
  // same-instance handler scans can skip non-matching defined tags without
  // loading tags_table (not a security boundary).
  using IsImportedField = IsLastField::Next<bool, 1>;
  using IndexField = IsImportedField::Next<uint32_t, 29>;
  uint32_t tag_and_kind;

  bool is_switch() const { return IsSwitchField::decode(tag_and_kind); }
  bool is_last() const { return IsLastField::decode(tag_and_kind); }
  bool is_imported() const { return IsImportedField::decode(tag_and_kind); }
  uint32_t index() const { return IndexField::decode(tag_and_kind); }

#if V8_ENABLE_WEBASSEMBLY
  void encode(SwitchKind kind, uint32_t tag_index, TagOrigin origin) {
    tag_and_kind = IsSwitchField::encode(kind == SwitchKind::kSwitch) |
                   IsLastField::encode(false) |
                   IsImportedField::encode(origin == TagOrigin::kImported) |
                   IndexField::encode(tag_index);
  }
#endif  // V8_ENABLE_WEBASSEMBLY

  void set_is_last(bool is_last) {
    tag_and_kind = IsLastField::update(tag_and_kind, is_last);
  }

  uint32_t raw_value() const { return tag_and_kind; }
};
static_assert(sizeof(EffectHandlerTagIndex) == sizeof(uint32_t));
static_assert(alignof(EffectHandlerTagIndex) == alignof(uint32_t));

#if V8_ENABLE_WEBASSEMBLY
// A module can have at most kV8MaxWasmImports imported tags plus
// kV8MaxWasmTags declared tags, so every valid tag index fits in IndexField.
static_assert(kV8MaxWasmImports + kV8MaxWasmTags <=
              EffectHandlerTagIndex::IndexField::kMax);

// Fixed-size entry stored in WasmCode's effect handler table, grouped into
// contiguous per-resume-site slices preserving source order within each site.
// Every handled call site emits at least one entry and flags its last entry
// with {tag_and_kind.is_last()} (CodeGenerator::RecordCallPosition); WasmCode
// construction CHECKs that the final table entry has {is_last()}, and
// relocations store a bounds-CHECKed entry index converted via pointer
// arithmetic into WasmCode::meta_data_, so scanning from a slice pointer to
// the next {is_last()} entry never leaves the table.
// {handler_delta} is relative to the resume call's return PC ({target_pc}).
// For switch handlers ({tag_and_kind.is_switch()}), {handler_delta} and
// {cont_sig} are unused.
struct EffectHandlerEntry {
  EffectHandlerTagIndex tag_and_kind;
  int32_t handler_delta;
  // Canonical signature of the suspended continuation (unused for switch).
  CanonicalTypeIndex cont_sig;
};
static_assert(sizeof(EffectHandlerEntry) == 12);
static_assert(alignof(EffectHandlerEntry) == 4);
ASSERT_TRIVIALLY_COPYABLE(EffectHandlerEntry);
#endif  // V8_ENABLE_WEBASSEMBLY

}  // namespace wasm
}  // namespace internal
}  // namespace v8

#endif  // V8_WASM_EFFECT_HANDLER_H_
