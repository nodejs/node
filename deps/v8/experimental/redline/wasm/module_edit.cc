// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/wasm/module_edit.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/wire_builder.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {
namespace wasm {

namespace {

constexpr uint32_t kMaxParsedCount = 1000000;

bool SetError(std::string* error, std::string msg) {
  if (error != nullptr) {
    *error = std::move(msg);
  }
  return false;
}

bool DecodeTypeEntry(std::span<const uint8_t> bytes, size_t* pos,
                     ParsedTypeEntry* entry, std::string* error) {
  if (*pos >= bytes.size()) {
    return SetError(error, "unexpected end of type entry");
  }
  ParsedTypeEntry out;
  if (bytes[*pos] == kTypeCodeSub || bytes[*pos] == kTypeCodeSubFinal) {
    out.has_subtype_prefix = true;
    out.is_final = (bytes[*pos] == kTypeCodeSubFinal);
    ++(*pos);
    uint32_t super_count = 0;
    if (!DecodeU32Leb(bytes, pos, &super_count) || super_count > 1) {
      return SetError(error, "invalid supertype count in type entry");
    }
    if (super_count == 1) {
      out.has_supertype = true;
      if (!DecodeU32Leb(bytes, pos, &out.supertype)) {
        return SetError(error, "failed to decode supertype index");
      }
    }
  }
  if (*pos < bytes.size() && bytes[*pos] == kTypeCodeShared) {
    out.is_shared = true;
    ++(*pos);
  }
  if (*pos < bytes.size() && bytes[*pos] == kTypeCodeDescribes) {
    out.has_describes = true;
    ++(*pos);
    if (!DecodeU32Leb(bytes, pos, &out.describes)) {
      return SetError(error, "failed to decode describes type index");
    }
  }
  if (*pos < bytes.size() && bytes[*pos] == kTypeCodeDescriptor) {
    out.has_descriptor = true;
    ++(*pos);
    if (!DecodeU32Leb(bytes, pos, &out.descriptor)) {
      return SetError(error, "failed to decode descriptor type index");
    }
  }
  if (*pos >= bytes.size()) {
    return SetError(error, "missing base type form");
  }
  const size_t base_start = *pos;
  const uint8_t base_code = bytes[(*pos)++];
  if (base_code == kTypeCodeFunc) {
    out.kind = TypeDefKind::kFunction;
    uint32_t param_count = 0;
    if (!DecodeU32Leb(bytes, pos, &param_count) ||
        param_count > kMaxParsedCount || param_count > bytes.size() - *pos) {
      return SetError(error, "invalid function param count");
    }
    out.params.resize(param_count);
    for (uint32_t i = 0; i < param_count; ++i) {
      if (!DecodeValueType(bytes, pos, &out.params[i])) {
        return SetError(error, "failed to decode function param type");
      }
    }
    uint32_t result_count = 0;
    if (!DecodeU32Leb(bytes, pos, &result_count) ||
        result_count > kMaxParsedCount || result_count > bytes.size() - *pos) {
      return SetError(error, "invalid function result count");
    }
    out.results.resize(result_count);
    for (uint32_t i = 0; i < result_count; ++i) {
      if (!DecodeValueType(bytes, pos, &out.results[i])) {
        return SetError(error, "failed to decode function result type");
      }
    }
  } else if (base_code == kTypeCodeStruct) {
    out.kind = TypeDefKind::kStruct;
    uint32_t field_count = 0;
    if (!DecodeU32Leb(bytes, pos, &field_count) ||
        field_count > kMaxParsedCount || field_count > bytes.size() - *pos) {
      return SetError(error, "invalid struct field count");
    }
    out.fields.resize(field_count);
    out.field_mutability.resize(field_count);
    for (uint32_t i = 0; i < field_count; ++i) {
      if (!DecodeStorageType(bytes, pos, &out.fields[i]) ||
          *pos >= bytes.size() || bytes[*pos] > 1) {
        return SetError(error, "failed to decode struct field");
      }
      out.field_mutability[i] = bytes[(*pos)++] != 0;
    }
  } else if (base_code == kTypeCodeArray) {
    out.kind = TypeDefKind::kArray;
    out.fields.resize(1);
    out.field_mutability.resize(1);
    if (!DecodeStorageType(bytes, pos, &out.fields[0]) ||
        *pos >= bytes.size() || bytes[*pos] > 1) {
      return SetError(error, "failed to decode array element type");
    }
    out.field_mutability[0] = bytes[(*pos)++] != 0;
  } else if (base_code == kTypeCodeCont) {
    out.kind = TypeDefKind::kCont;
    out.is_raw_base = true;
    ValueType target;
    if (!DecodeHeapType(bytes, pos, &target)) {
      return SetError(error, "failed to decode continuation heap type");
    }
    out.raw_base_bytes.assign(
        bytes.begin() + static_cast<ptrdiff_t>(base_start),
        bytes.begin() + static_cast<ptrdiff_t>(*pos));
  } else {
    return SetError(error, "unknown base type form in type section");
  }
  *entry = std::move(out);
  return true;
}

bool EncodeTypeEntry(const ParsedTypeEntry& entry, std::vector<uint8_t>* out,
                     std::string* error) {
  if (entry.has_subtype_prefix || !entry.is_final || entry.has_supertype) {
    out->push_back(entry.is_final ? kTypeCodeSubFinal : kTypeCodeSub);
    if (entry.has_supertype) {
      EncodeU32Leb(1, out);
      EncodeU32Leb(entry.supertype, out);
    } else {
      EncodeU32Leb(0, out);
    }
  }
  if (entry.is_shared) {
    out->push_back(kTypeCodeShared);
  }
  if (entry.has_describes) {
    out->push_back(kTypeCodeDescribes);
    EncodeU32Leb(entry.describes, out);
  }
  if (entry.has_descriptor) {
    out->push_back(kTypeCodeDescriptor);
    EncodeU32Leb(entry.descriptor, out);
  }
  if (entry.is_raw_base) {
    if (entry.raw_base_bytes.empty()) {
      return SetError(error, "empty raw base type bytes");
    }
    out->insert(out->end(), entry.raw_base_bytes.begin(),
                entry.raw_base_bytes.end());
    return true;
  }
  switch (entry.kind) {
    case TypeDefKind::kFunction:
      out->push_back(kTypeCodeFunc);
      EncodeU32Leb(static_cast<uint32_t>(entry.params.size()), out);
      for (const ValueType& t : entry.params) {
        if (!EncodeValueType(t, out, /*allow_extended=*/true)) {
          return SetError(error, "failed to encode function parameter type");
        }
      }
      EncodeU32Leb(static_cast<uint32_t>(entry.results.size()), out);
      for (const ValueType& t : entry.results) {
        if (!EncodeValueType(t, out, /*allow_extended=*/true)) {
          return SetError(error, "failed to encode function return type");
        }
      }
      return true;
    case TypeDefKind::kStruct:
      if (entry.fields.size() != entry.field_mutability.size()) {
        return SetError(error, "struct field and mutability sizes differ");
      }
      out->push_back(kTypeCodeStruct);
      EncodeU32Leb(static_cast<uint32_t>(entry.fields.size()), out);
      for (size_t i = 0; i < entry.fields.size(); ++i) {
        if (!EncodeStorageType(entry.fields[i], out, /*allow_extended=*/true)) {
          return SetError(error, "failed to encode struct field type");
        }
        out->push_back(entry.field_mutability[i] ? 1 : 0);
      }
      return true;
    case TypeDefKind::kArray:
      if (entry.fields.size() != 1 || entry.field_mutability.size() != 1) {
        return SetError(error, "array type entry requires one element type");
      }
      out->push_back(kTypeCodeArray);
      if (!EncodeStorageType(entry.fields[0], out, /*allow_extended=*/true)) {
        return SetError(error, "failed to encode array element type");
      }
      out->push_back(entry.field_mutability[0] ? 1 : 0);
      return true;
    case TypeDefKind::kCont:
      return SetError(error, "continuation entry requires raw_base_bytes");
  }
  return SetError(error, "unknown type entry kind");
}

bool DecodeLimits(std::span<const uint8_t> bytes, size_t* pos,
                  bool* has_maximum, bool* shared, bool* is_64bit,
                  uint64_t* initial, uint64_t* maximum, std::string* error) {
  if (*pos >= bytes.size()) {
    return SetError(error, "unexpected end of limits flags");
  }
  const uint8_t flags = bytes[(*pos)++];
  if ((flags & ~0x7u) != 0) {
    return SetError(error, "invalid limits flags");
  }
  *has_maximum = (flags & 0x1u) != 0;
  *shared = (flags & 0x2u) != 0;
  *is_64bit = (flags & 0x4u) != 0;
  if (*is_64bit) {
    if (!DecodeU64Leb(bytes, pos, initial)) {
      return SetError(error, "failed to decode 64-bit initial limit");
    }
    if (*has_maximum && !DecodeU64Leb(bytes, pos, maximum)) {
      return SetError(error, "failed to decode 64-bit maximum limit");
    }
  } else {
    uint32_t init32 = 0;
    if (!DecodeU32Leb(bytes, pos, &init32)) {
      return SetError(error, "failed to decode 32-bit initial limit");
    }
    *initial = init32;
    if (*has_maximum) {
      uint32_t max32 = 0;
      if (!DecodeU32Leb(bytes, pos, &max32)) {
        return SetError(error, "failed to decode 32-bit maximum limit");
      }
      *maximum = max32;
    }
  }
  if (!*has_maximum) {
    *maximum = 0;
  }
  return true;
}

// Canonical WebAssembly section rank matching V8's `CheckSectionOrder`.
// Returns -1 for unknown or custom sections.
int SectionOrderRank(uint8_t section_id) {
  switch (section_id) {
    case kSectionType:
      return 1;
    case kSectionImport:
      return 2;
    case kSectionFunction:
      return 3;
    case kSectionTable:
      return 4;
    case kSectionMemory:
      return 5;
    case kSectionTag:
      return 6;
    case kSectionStringRef:
      return 7;
    case kSectionGlobal:
      return 8;
    case kSectionExport:
      return 9;
    case kSectionStart:
      return 10;
    case kSectionElement:
      return 11;
    case kSectionDataCount:
      return 12;
    case kSectionCode:
      return 13;
    case kSectionData:
      return 14;
    default:
      return -1;
  }
}

bool IsVectorSection(uint8_t section_id) {
  return section_id == kSectionType || section_id == kSectionImport ||
         section_id == kSectionFunction || section_id == kSectionTable ||
         section_id == kSectionMemory || section_id == kSectionTag ||
         section_id == kSectionGlobal || section_id == kSectionExport ||
         section_id == kSectionElement || section_id == kSectionCode ||
         section_id == kSectionData;
}

void EmitSection(uint8_t section_id, std::span<const uint8_t> payload,
                 std::vector<uint8_t>* out) {
  out->push_back(section_id);
  EncodeU32Leb(static_cast<uint32_t>(payload.size()), out);
  out->insert(out->end(), payload.begin(), payload.end());
}

void EmitCustomSection(const CustomSectionInsert& cs,
                       std::vector<uint8_t>* out) {
  std::vector<uint8_t> raw;
  raw.reserve(5 + cs.name.size() + cs.payload.size());
  EncodeUtf8Name(cs.name, &raw);
  raw.insert(raw.end(), cs.payload.begin(), cs.payload.end());
  EmitSection(kSectionCustom, raw, out);
}

bool BuildAppendedStringRefPayload(std::optional<std::span<const uint8_t>> orig,
                                   std::span<const std::string> added,
                                   std::vector<uint8_t>* out_payload,
                                   std::string* error) {
  uint32_t orig_count = 0;
  std::span<const uint8_t> tail;
  if (orig.has_value()) {
    size_t pos = 0;
    uint32_t deferred = 0;
    if (!DecodeU32Leb(*orig, &pos, &deferred) || deferred != 0) {
      return SetError(error, "unsupported deferred count in stringref section");
    }
    if (!DecodeU32Leb(*orig, &pos, &orig_count)) {
      return SetError(error, "failed to decode stringref literal count");
    }
    tail = orig->subspan(pos);
  }
  const uint32_t added_count = static_cast<uint32_t>(added.size());
  if (orig_count > std::numeric_limits<uint32_t>::max() - added_count) {
    return SetError(error, "stringref literal count overflows uint32");
  }
  out_payload->clear();
  EncodeU32Leb(0, out_payload);
  EncodeU32Leb(orig_count + added_count, out_payload);
  out_payload->insert(out_payload->end(), tail.begin(), tail.end());
  for (const std::string& lit : added) {
    EncodeUtf8Name(lit, out_payload);
  }
  return true;
}

bool BuildAppendedVectorPayload(std::span<const uint8_t> orig_payload,
                                uint32_t added_count,
                                std::span<const uint8_t> added_bytes,
                                std::vector<uint8_t>* out_payload,
                                uint32_t* out_new_count, std::string* error) {
  size_t pos = 0;
  uint32_t orig_count = 0;
  if (!DecodeU32Leb(orig_payload, &pos, &orig_count)) {
    return SetError(error, "failed to decode existing section count");
  }
  if (orig_count > std::numeric_limits<uint32_t>::max() - added_count) {
    return SetError(error, "section entry count overflows uint32");
  }
  const uint32_t new_count = orig_count + added_count;
  const uint64_t new_size =
      5 + (orig_payload.size() - pos) + added_bytes.size();
  if (new_size > std::numeric_limits<uint32_t>::max()) {
    return SetError(error, "edited section exceeds 32-bit size limit");
  }
  out_payload->clear();
  out_payload->reserve(static_cast<size_t>(new_size));
  EncodeU32Leb(new_count, out_payload);
  out_payload->insert(out_payload->end(),
                      orig_payload.begin() + static_cast<ptrdiff_t>(pos),
                      orig_payload.end());
  out_payload->insert(out_payload->end(), added_bytes.begin(),
                      added_bytes.end());
  if (out_new_count != nullptr) {
    *out_new_count = new_count;
  }
  return true;
}

}  // namespace

bool ApplyModuleSectionEdits(std::span<const uint8_t> module_bytes,
                             const ModuleAnalysis& analysis,
                             const ModuleEditPlan& plan,
                             std::vector<uint8_t>* out_module,
                             std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  if (module_bytes.size() < kWasmHeaderSize ||
      module_bytes.size() != analysis.wire_size) {
    return SetError(error, "module bytes do not match analysis wire_size");
  }
  if (plan.appends.empty() && plan.replacements.empty() &&
      plan.removals.empty() && plan.stringref_appends.empty() &&
      plan.custom_sections.empty() && !plan.ensure_data_count) {
    return SetError(error, "empty module edit plan");
  }

  // Merge appends by section id so callers can pass multiple entries cleanly.
  struct MergedAppend {
    uint32_t added_count = 0;
    std::vector<uint8_t> added_bytes;
  };
  std::map<uint8_t, MergedAppend> pending;
  for (const VectorSectionAppend& a : plan.appends) {
    if (!IsVectorSection(a.section_id) || a.added_count == 0) {
      return SetError(error, "unsupported section id or zero added_count");
    }
    MergedAppend& m = pending[a.section_id];
    if (m.added_count > std::numeric_limits<uint32_t>::max() - a.added_count) {
      return SetError(error, "merged section count overflows uint32");
    }
    m.added_count += a.added_count;
    m.added_bytes.insert(m.added_bytes.end(), a.added_bytes.begin(),
                         a.added_bytes.end());
  }

  // Locate existing standard sections and check byte bounds.
  std::map<uint8_t, size_t> existing_index;
  for (size_t i = 0; i < analysis.sections.size(); ++i) {
    const SectionInfo& sec = analysis.sections[i];
    if (static_cast<uint64_t>(sec.offset) + sec.size > module_bytes.size() ||
        static_cast<uint64_t>(sec.payload_offset) + sec.payload_size >
            module_bytes.size()) {
      return SetError(error, "section bounds exceed module bytes");
    }
    if (sec.id != kSectionCustom) {
      existing_index[sec.id] = i;
    }
  }

  // Compute updated payloads for existing sections and new sections to insert.
  std::map<size_t, std::vector<uint8_t>> replacement_payloads;
  // Keyed by canonical order rank so newly created sections emit in order.
  std::map<int, std::pair<uint8_t, std::vector<uint8_t>>> new_sections;
  std::vector<bool> removed_sections(analysis.sections.size(), false);

  for (const SectionReplace& r : plan.replacements) {
    if (r.section_id == kSectionCustom) {
      return SetError(error, "cannot replace custom section by id");
    }
    if (pending.contains(r.section_id)) {
      return SetError(error, "cannot both append and replace the same section");
    }
    auto it = existing_index.find(r.section_id);
    if (it == existing_index.end()) {
      return SetError(error, "replacement target section does not exist");
    }
    if (!replacement_payloads.emplace(it->second, r.new_payload).second) {
      return SetError(error, "duplicate section replacement in plan");
    }
  }

  for (uint8_t sec_id : plan.removals) {
    if (sec_id == kSectionCustom) {
      return SetError(error, "cannot remove custom section by id");
    }
    if (pending.contains(sec_id)) {
      return SetError(error, "cannot both append and remove the same section");
    }
    auto it = existing_index.find(sec_id);
    if (it == existing_index.end()) {
      return SetError(error, "removal target section does not exist");
    }
    if (replacement_payloads.contains(it->second)) {
      return SetError(error, "cannot both replace and remove the same section");
    }
    if (removed_sections[it->second]) {
      return SetError(error, "duplicate section removal in plan");
    }
    removed_sections[it->second] = true;
  }

  bool data_edited = false;
  uint32_t new_data_count = 0;
  for (const auto& [sec_id, m] : pending) {
    auto it = existing_index.find(sec_id);
    std::vector<uint8_t> payload;
    uint32_t total_count = m.added_count;
    if (it != existing_index.end()) {
      const SectionInfo& sec = analysis.sections[it->second];
      const std::span<const uint8_t> orig_payload =
          module_bytes.subspan(sec.payload_offset, sec.payload_size);
      if (!BuildAppendedVectorPayload(orig_payload, m.added_count,
                                      m.added_bytes, &payload, &total_count,
                                      error)) {
        return false;
      }
      replacement_payloads[it->second] = std::move(payload);
    } else {
      payload.reserve(5 + m.added_bytes.size());
      EncodeU32Leb(m.added_count, &payload);
      payload.insert(payload.end(), m.added_bytes.begin(), m.added_bytes.end());
      new_sections[SectionOrderRank(sec_id)] = {sec_id, std::move(payload)};
    }
    if (sec_id == kSectionData) {
      data_edited = true;
      new_data_count = total_count;
    }
  }

  // Keep `DataCount` in sync with `Data` whenever `Data` grows.
  if (data_edited) {
    auto dc_it = existing_index.find(kSectionDataCount);
    if (dc_it != existing_index.end()) {
      std::vector<uint8_t> dc_payload;
      EncodeU32Leb(new_data_count, &dc_payload);
      replacement_payloads[dc_it->second] = std::move(dc_payload);
    } else if (plan.ensure_data_count) {
      std::vector<uint8_t> dc_payload;
      EncodeU32Leb(new_data_count, &dc_payload);
      new_sections[SectionOrderRank(kSectionDataCount)] = {
          kSectionDataCount, std::move(dc_payload)};
    }
  } else if (plan.ensure_data_count &&
             !existing_index.contains(kSectionDataCount)) {
    std::vector<uint8_t> dc_payload;
    EncodeU32Leb(analysis.num_data_segments, &dc_payload);
    new_sections[SectionOrderRank(kSectionDataCount)] = {kSectionDataCount,
                                                         std::move(dc_payload)};
  }

  if (!plan.stringref_appends.empty()) {
    auto sr_it = existing_index.find(kSectionStringRef);
    if (sr_it != existing_index.end() &&
        (replacement_payloads.contains(sr_it->second) ||
         removed_sections[sr_it->second])) {
      return SetError(error, "cannot both append and replace/remove stringref");
    }
    std::vector<uint8_t> sr_payload;
    std::optional<std::span<const uint8_t>> orig;
    if (sr_it != existing_index.end()) {
      const SectionInfo& sec = analysis.sections[sr_it->second];
      orig = module_bytes.subspan(sec.payload_offset, sec.payload_size);
    }
    if (!BuildAppendedStringRefPayload(orig, plan.stringref_appends,
                                       &sr_payload, error)) {
      return false;
    }
    if (sr_it != existing_index.end()) {
      replacement_payloads[sr_it->second] = std::move(sr_payload);
    } else {
      new_sections[SectionOrderRank(kSectionStringRef)] = {
          kSectionStringRef, std::move(sr_payload)};
    }
  }

  std::vector<uint8_t> result;
  result.reserve(module_bytes.size() + 128);
  result.insert(result.end(), module_bytes.begin(),
                module_bytes.begin() + kWasmHeaderSize);

  const int code_rank = SectionOrderRank(kSectionCode);
  bool emitted_before_code_custom = false;
  auto emit_before_code_custom = [&]() {
    if (emitted_before_code_custom) {
      return;
    }
    emitted_before_code_custom = true;
    for (const CustomSectionInsert& cs : plan.custom_sections) {
      if (cs.before_code) {
        EmitCustomSection(cs, &result);
      }
    }
  };
  auto next_new = new_sections.begin();
  auto flush_new_until = [&](int limit_rank) {
    while (next_new != new_sections.end() && next_new->first < limit_rank) {
      if (next_new->first >= code_rank) {
        emit_before_code_custom();
      }
      EmitSection(next_new->second.first, next_new->second.second, &result);
      ++next_new;
    }
    if (limit_rank >= code_rank) {
      emit_before_code_custom();
    }
  };

  for (size_t i = 0; i < analysis.sections.size(); ++i) {
    const SectionInfo& sec = analysis.sections[i];
    const int rank = SectionOrderRank(sec.id);
    if (rank > 0) {
      flush_new_until(rank);
    }
    if (removed_sections[i]) {
      continue;
    }
    auto rep = replacement_payloads.find(i);
    if (rep != replacement_payloads.end()) {
      EmitSection(sec.id, rep->second, &result);
    } else {
      const std::span<const uint8_t> raw =
          module_bytes.subspan(sec.offset, sec.size);
      result.insert(result.end(), raw.begin(), raw.end());
    }
  }
  flush_new_until(std::numeric_limits<int>::max());
  for (const CustomSectionInsert& cs : plan.custom_sections) {
    if (!cs.before_code) {
      EmitCustomSection(cs, &result);
    }
  }

  *out_module = std::move(result);
  return true;
}

bool ReplaceSectionPayload(std::span<const uint8_t> module_bytes,
                           const ModuleAnalysis& analysis, uint8_t section_id,
                           std::span<const uint8_t> new_payload,
                           std::vector<uint8_t>* out_module,
                           std::string* error) {
  ModuleEditPlan plan;
  plan.replacements.push_back(SectionReplace{
      section_id,
      std::vector<uint8_t>(new_payload.begin(), new_payload.end())});
  return ApplyModuleSectionEdits(module_bytes, analysis, plan, out_module,
                                 error);
}

bool EditFunctionLocalDecl(std::span<const uint8_t> module_bytes,
                           const ModuleAnalysis& analysis,
                           uint32_t function_index, uint32_t local_index,
                           ValueType new_type, std::vector<uint8_t>* out_module,
                           std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  const FunctionAnalysis* fn = analysis.FindDefinedFunction(function_index);
  if (fn == nullptr) {
    return SetError(error, "function is not a defined function");
  }
  if (local_index < fn->params.size() || local_index >= fn->NumLocals()) {
    return SetError(error, "local_index is not a declared non-param local");
  }
  std::vector<uint8_t> new_type_bytes;
  if (!EncodeValueType(new_type, &new_type_bytes, /*allow_extended=*/true)) {
    return SetError(error, "failed to encode new local value type");
  }
  const uint64_t body_end =
      static_cast<uint64_t>(fn->body_offset) + fn->body_size;
  if (fn->code_offset < fn->body_offset || fn->code_offset > body_end ||
      body_end > module_bytes.size()) {
    return SetError(error, "function local header bounds exceed module");
  }
  const std::span<const uint8_t> orig_decls =
      module_bytes.subspan(fn->body_offset, fn->code_offset - fn->body_offset);
  size_t pos = 0;
  uint32_t num_groups = 0;
  if (!DecodeU32Leb(orig_decls, &pos, &num_groups)) {
    return SetError(error, "failed to decode local group count");
  }

  std::vector<uint8_t> groups_buf;
  groups_buf.reserve(orig_decls.size() + 8);
  uint32_t new_num_groups = 0;
  uint32_t cursor = static_cast<uint32_t>(fn->params.size());
  bool replaced = false;

  for (uint32_t g = 0; g < num_groups; ++g) {
    uint32_t count = 0;
    if (!DecodeU32Leb(orig_decls, &pos, &count) ||
        count > std::numeric_limits<uint32_t>::max() - cursor) {
      return SetError(error, "failed to decode local group count");
    }
    const size_t type_start = pos;
    ValueType orig_type;
    if (!DecodeValueType(orig_decls, &pos, &orig_type)) {
      return SetError(error, "failed to decode local group value type");
    }
    const std::span<const uint8_t> orig_type_bytes =
        orig_decls.subspan(type_start, pos - type_start);

    if (local_index >= cursor && local_index < cursor + count) {
      const uint32_t before = local_index - cursor;
      const uint32_t after = count - before - 1;
      if (before > 0) {
        EncodeU32Leb(before, &groups_buf);
        groups_buf.insert(groups_buf.end(), orig_type_bytes.begin(),
                          orig_type_bytes.end());
        ++new_num_groups;
      }
      EncodeU32Leb(1, &groups_buf);
      groups_buf.insert(groups_buf.end(), new_type_bytes.begin(),
                        new_type_bytes.end());
      ++new_num_groups;
      if (after > 0) {
        EncodeU32Leb(after, &groups_buf);
        groups_buf.insert(groups_buf.end(), orig_type_bytes.begin(),
                          orig_type_bytes.end());
        ++new_num_groups;
      }
      replaced = true;
    } else {
      EncodeU32Leb(count, &groups_buf);
      groups_buf.insert(groups_buf.end(), orig_type_bytes.begin(),
                        orig_type_bytes.end());
      ++new_num_groups;
    }
    cursor += count;
  }

  if (pos != orig_decls.size() || !replaced) {
    return SetError(error, "local declarations did not match local_index");
  }

  std::vector<uint8_t> new_decls;
  new_decls.reserve(groups_buf.size() + 5);
  EncodeU32Leb(new_num_groups, &new_decls);
  new_decls.insert(new_decls.end(), groups_buf.begin(), groups_buf.end());

  return ReplaceFunctionBodyRange(
      module_bytes, analysis, function_index, fn->body_offset,
      fn->code_offset - fn->body_offset, new_decls, out_module, error);
}

bool ParseTypeSection(std::span<const uint8_t> payload, ParsedTypeSection* out,
                      std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  if (out == nullptr) {
    return SetError(error, "null output for ParseTypeSection");
  }
  size_t pos = 0;
  uint32_t top_count = 0;
  if (!DecodeU32Leb(payload, &pos, &top_count) || top_count > kMaxParsedCount ||
      top_count > payload.size() - pos) {
    return SetError(error, "failed to decode type section entry count");
  }
  ParsedTypeSection parsed;
  parsed.groups.reserve(top_count);
  for (uint32_t i = 0; i < top_count; ++i) {
    if (pos >= payload.size()) {
      return SetError(error, "unexpected end of type section");
    }
    ParsedRecGroup group;
    uint32_t group_size = 1;
    if (payload[pos] == kTypeCodeRec) {
      group.explicit_rec = true;
      ++pos;
      if (!DecodeU32Leb(payload, &pos, &group_size) ||
          group_size > kMaxParsedCount || group_size > payload.size() - pos) {
        return SetError(error, "failed to decode rec group size");
      }
    }
    group.types.resize(group_size);
    for (uint32_t j = 0; j < group_size; ++j) {
      if (!DecodeTypeEntry(payload, &pos, &group.types[j], error)) {
        return false;
      }
    }
    parsed.groups.push_back(std::move(group));
  }
  if (pos != payload.size()) {
    return SetError(error, "trailing bytes in type section");
  }
  *out = std::move(parsed);
  return true;
}

bool EncodeRecGroup(const ParsedRecGroup& group, std::vector<uint8_t>* out,
                    std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  if (out == nullptr) {
    return SetError(error, "null output for EncodeRecGroup");
  }
  const bool emit_rec = group.explicit_rec || group.types.size() != 1;
  if (emit_rec) {
    out->push_back(kTypeCodeRec);
    EncodeU32Leb(static_cast<uint32_t>(group.types.size()), out);
  }
  for (const ParsedTypeEntry& entry : group.types) {
    if (!EncodeTypeEntry(entry, out, error)) {
      return false;
    }
  }
  return true;
}

bool EncodeTypeSection(const ParsedTypeSection& sec,
                       std::vector<uint8_t>* out_payload, std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  if (out_payload == nullptr) {
    return SetError(error, "null output for EncodeTypeSection");
  }
  std::vector<uint8_t> buf;
  EncodeU32Leb(static_cast<uint32_t>(sec.groups.size()), &buf);
  for (const ParsedRecGroup& group : sec.groups) {
    if (!EncodeRecGroup(group, &buf, error)) {
      return false;
    }
  }
  *out_payload = std::move(buf);
  return true;
}

bool ParseGlobalSection(std::span<const uint8_t> payload,
                        std::vector<ParsedGlobalEntry>* out,
                        std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  if (out == nullptr) {
    return SetError(error, "null output for ParseGlobalSection");
  }
  size_t pos = 0;
  uint32_t count = 0;
  if (!DecodeU32Leb(payload, &pos, &count) || count > kMaxParsedCount ||
      count > payload.size() - pos) {
    return SetError(error, "failed to decode global section count");
  }
  std::vector<ParsedGlobalEntry> parsed(count);
  for (uint32_t i = 0; i < count; ++i) {
    if (!DecodeValueType(payload, &pos, &parsed[i].type)) {
      return SetError(error, "failed to decode global value type");
    }
    if (pos >= payload.size() || payload[pos] > 0x3u) {
      return SetError(error, "invalid global flags byte");
    }
    const uint8_t flags = payload[pos++];
    parsed[i].mut = (flags & 0x1u) != 0;
    parsed[i].shared = (flags & 0x2u) != 0;
    const size_t init_start = pos;
    if (!SkipConstExpr(payload, &pos)) {
      return SetError(error, "failed to decode global init expression");
    }
    parsed[i].init_expr.assign(
        payload.begin() + static_cast<ptrdiff_t>(init_start),
        payload.begin() + static_cast<ptrdiff_t>(pos));
  }
  if (pos != payload.size()) {
    return SetError(error, "trailing bytes in global section");
  }
  *out = std::move(parsed);
  return true;
}

bool EncodeGlobalSection(std::span<const ParsedGlobalEntry> entries,
                         std::vector<uint8_t>* out_payload,
                         std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  if (out_payload == nullptr) {
    return SetError(error, "null output for EncodeGlobalSection");
  }
  std::vector<uint8_t> buf;
  EncodeU32Leb(static_cast<uint32_t>(entries.size()), &buf);
  for (const ParsedGlobalEntry& g : entries) {
    if (!EncodeValueType(g.type, &buf, /*allow_extended=*/true)) {
      return SetError(error, "failed to encode global value type");
    }
    const uint8_t flags = (g.mut ? 0x1u : 0u) | (g.shared ? 0x2u : 0u);
    buf.push_back(flags);
    if (g.init_expr.empty()) {
      return SetError(error, "empty global init expression");
    }
    buf.insert(buf.end(), g.init_expr.begin(), g.init_expr.end());
  }
  *out_payload = std::move(buf);
  return true;
}

bool ParseTableSection(std::span<const uint8_t> payload,
                       std::vector<ParsedTableEntry>* out, std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  if (out == nullptr) {
    return SetError(error, "null output for ParseTableSection");
  }
  size_t pos = 0;
  uint32_t count = 0;
  if (!DecodeU32Leb(payload, &pos, &count) || count > kMaxParsedCount ||
      count > payload.size() - pos) {
    return SetError(error, "failed to decode table section count");
  }
  std::vector<ParsedTableEntry> parsed(count);
  for (uint32_t i = 0; i < count; ++i) {
    if (pos >= payload.size()) {
      return SetError(error, "unexpected end of table entry");
    }
    if (payload[pos] == kTableWithInitCode) {
      parsed[i].has_initializer = true;
      ++pos;
      if (pos >= payload.size() || payload[pos] != 0) {
        return SetError(error, "invalid table reserved byte");
      }
      ++pos;
    }
    if (!DecodeValueType(payload, &pos, &parsed[i].elem_type)) {
      return SetError(error, "failed to decode table element type");
    }
    if (!DecodeLimits(payload, &pos, &parsed[i].has_maximum, &parsed[i].shared,
                      &parsed[i].is_64bit, &parsed[i].initial,
                      &parsed[i].maximum, error)) {
      return false;
    }
    if (parsed[i].has_initializer) {
      const size_t init_start = pos;
      if (!SkipConstExpr(payload, &pos)) {
        return SetError(error, "failed to decode table init expression");
      }
      parsed[i].init_expr.assign(
          payload.begin() + static_cast<ptrdiff_t>(init_start),
          payload.begin() + static_cast<ptrdiff_t>(pos));
    }
  }
  if (pos != payload.size()) {
    return SetError(error, "trailing bytes in table section");
  }
  *out = std::move(parsed);
  return true;
}

bool EncodeTableSection(std::span<const ParsedTableEntry> entries,
                        std::vector<uint8_t>* out_payload, std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  if (out_payload == nullptr) {
    return SetError(error, "null output for EncodeTableSection");
  }
  std::vector<uint8_t> buf;
  EncodeU32Leb(static_cast<uint32_t>(entries.size()), &buf);
  for (const ParsedTableEntry& t : entries) {
    if (t.has_initializer) {
      buf.push_back(kTableWithInitCode);
      buf.push_back(0x00);
    }
    if (!EncodeValueType(t.elem_type, &buf, /*allow_extended=*/true)) {
      return SetError(error, "failed to encode table element type");
    }
    EncodeLimits(t.has_maximum, t.shared, t.is_64bit, t.initial, t.maximum,
                 &buf);
    if (t.has_initializer) {
      if (t.init_expr.empty()) {
        return SetError(error, "empty table init expression");
      }
      buf.insert(buf.end(), t.init_expr.begin(), t.init_expr.end());
    }
  }
  *out_payload = std::move(buf);
  return true;
}

bool ParseMemorySection(std::span<const uint8_t> payload,
                        std::vector<ParsedMemoryEntry>* out,
                        std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  if (out == nullptr) {
    return SetError(error, "null output for ParseMemorySection");
  }
  size_t pos = 0;
  uint32_t count = 0;
  if (!DecodeU32Leb(payload, &pos, &count) || count > kMaxParsedCount ||
      count > payload.size() - pos) {
    return SetError(error, "failed to decode memory section count");
  }
  std::vector<ParsedMemoryEntry> parsed(count);
  for (uint32_t i = 0; i < count; ++i) {
    if (!DecodeLimits(payload, &pos, &parsed[i].has_maximum,
                      &parsed[i].is_shared, &parsed[i].is_64bit,
                      &parsed[i].initial, &parsed[i].maximum, error)) {
      return false;
    }
  }
  if (pos != payload.size()) {
    return SetError(error, "trailing bytes in memory section");
  }
  *out = std::move(parsed);
  return true;
}

bool EncodeMemorySection(std::span<const ParsedMemoryEntry> entries,
                         std::vector<uint8_t>* out_payload,
                         std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  if (out_payload == nullptr) {
    return SetError(error, "null output for EncodeMemorySection");
  }
  std::vector<uint8_t> buf;
  EncodeU32Leb(static_cast<uint32_t>(entries.size()), &buf);
  for (const ParsedMemoryEntry& m : entries) {
    EncodeLimits(m.has_maximum, m.is_shared, m.is_64bit, m.initial, m.maximum,
                 &buf);
  }
  *out_payload = std::move(buf);
  return true;
}

namespace {

std::optional<std::span<const uint8_t>> FindSectionPayload(
    std::span<const uint8_t> module_bytes, const ModuleAnalysis& analysis,
    uint8_t section_id) {
  for (const SectionInfo& sec : analysis.sections) {
    if (sec.id == section_id &&
        static_cast<uint64_t>(sec.payload_offset) + sec.payload_size <=
            module_bytes.size()) {
      return module_bytes.subspan(sec.payload_offset, sec.payload_size);
    }
  }
  return std::nullopt;
}

template <typename SkipEntry>
bool SliceVectorSectionPrefix(std::span<const uint8_t> orig_payload,
                              uint32_t keep_count, SkipEntry&& skip_entry,
                              std::vector<uint8_t>* out_payload,
                              std::string* error) {
  size_t pos = 0;
  uint32_t orig_count = 0;
  if (!DecodeU32Leb(orig_payload, &pos, &orig_count)) {
    return SetError(error, "failed to decode section count");
  }
  if (keep_count > orig_count) {
    return SetError(error, "kept entry count exceeds existing count");
  }
  const size_t entries_start = pos;
  for (uint32_t i = 0; i < keep_count; ++i) {
    if (!skip_entry(orig_payload, &pos)) {
      return SetError(error, "failed to advance past kept section entry");
    }
  }
  out_payload->clear();
  out_payload->reserve(5 + (pos - entries_start));
  EncodeU32Leb(keep_count, out_payload);
  out_payload->insert(
      out_payload->end(),
      orig_payload.begin() + static_cast<ptrdiff_t>(entries_start),
      orig_payload.begin() + static_cast<ptrdiff_t>(pos));
  return true;
}

uint32_t CountImportedGlobals(const ModuleAnalysis& analysis) {
  uint32_t imported = 0;
  for (const GlobalInfo& g : analysis.globals) {
    if (!g.is_imported) {
      break;
    }
    ++imported;
  }
  return imported;
}

bool ScanDataSectionOffsets(std::span<const uint8_t> payload,
                            std::vector<uint32_t>* out_globals) {
  size_t pos = 0;
  uint32_t count = 0;
  if (!DecodeU32Leb(payload, &pos, &count) || count > payload.size() - pos) {
    return false;
  }
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t flag = 0;
    if (!DecodeU32Leb(payload, &pos, &flag) || (flag & ~0x0bu) != 0) {
      return false;
    }
    const uint32_t status = flag & 0x03u;
    if (status > 2u) {
      return false;
    }
    if (status == 2u) {
      uint32_t mem_index = 0;
      if (!DecodeU32Leb(payload, &pos, &mem_index)) {
        return false;
      }
    }
    if (status == 0u || status == 2u) {
      const size_t expr_start = pos;
      if (!SkipConstExpr(payload, &pos) ||
          !ScanConstExprRefs(payload.subspan(expr_start, pos - expr_start),
                             nullptr, out_globals, nullptr)) {
        return false;
      }
    }
    uint32_t data_len = 0;
    if (!DecodeU32Leb(payload, &pos, &data_len) ||
        data_len > payload.size() - pos) {
      return false;
    }
    pos += data_len;
  }
  return pos == payload.size();
}

bool ScanElementSectionRefs(std::span<const uint8_t> payload,
                            std::vector<uint32_t>* out_funcs,
                            std::vector<uint32_t>* out_globals,
                            std::vector<uint32_t>* out_types) {
  size_t pos = 0;
  uint32_t seg_count = 0;
  if (!DecodeU32Leb(payload, &pos, &seg_count) ||
      seg_count > payload.size() - pos) {
    return false;
  }
  for (uint32_t i = 0; i < seg_count; ++i) {
    uint32_t flag = 0;
    if (!DecodeU32Leb(payload, &pos, &flag) || (flag & ~0x0fu) != 0) {
      return false;
    }
    const bool non_active = (flag & 1u) != 0;
    const bool has_idx_or_decl = (flag & 2u) != 0;
    const bool expr_elems = (flag & 4u) != 0;
    if (!non_active && has_idx_or_decl) {
      uint32_t table_index = 0;
      if (!DecodeU32Leb(payload, &pos, &table_index)) {
        return false;
      }
    }
    if (!non_active) {
      const size_t offset_start = pos;
      if (!SkipConstExpr(payload, &pos) ||
          !ScanConstExprRefs(payload.subspan(offset_start, pos - offset_start),
                             out_funcs, out_globals, out_types)) {
        return false;
      }
    }
    const bool backwards_compat = !non_active && !has_idx_or_decl;
    if (!backwards_compat) {
      if (expr_elems) {
        ValueType vt;
        if (!DecodeValueType(payload, &pos, &vt)) {
          return false;
        }
        if (out_types != nullptr && vt.IsIndexedRef()) {
          out_types->push_back(vt.type_index);
        }
      } else {
        if (pos >= payload.size()) {
          return false;
        }
        ++pos;
      }
    }
    uint32_t elem_count = 0;
    if (!DecodeU32Leb(payload, &pos, &elem_count) ||
        elem_count > payload.size() - pos) {
      return false;
    }
    for (uint32_t j = 0; j < elem_count; ++j) {
      if (expr_elems) {
        const size_t item_start = pos;
        if (!SkipConstExpr(payload, &pos) ||
            !ScanConstExprRefs(payload.subspan(item_start, pos - item_start),
                               out_funcs, out_globals, out_types)) {
          return false;
        }
      } else {
        uint32_t fi = 0;
        if (!DecodeU32Leb(payload, &pos, &fi)) {
          return false;
        }
        if (out_funcs != nullptr) {
          out_funcs->push_back(fi);
        }
      }
    }
  }
  return pos == payload.size();
}

void CollectOpFuncRefs(std::span<const uint8_t> module_bytes, uint32_t opcode,
                       uint32_t offset, uint32_t length,
                       std::vector<uint32_t>* out) {
  if ((opcode != kOpCall && opcode != kOpReturnCall && opcode != kOpRefFunc) ||
      length <= 1 ||
      static_cast<uint64_t>(offset) + length > module_bytes.size()) {
    return;
  }
  const std::span<const uint8_t> slice = module_bytes.subspan(offset, length);
  size_t pos = 1;
  uint32_t target = 0;
  if (DecodeU32Leb(slice, &pos, &target)) {
    out->push_back(target);
  }
}

void CollectOpGlobalRefs(std::span<const uint8_t> module_bytes, uint32_t opcode,
                         uint32_t offset, uint32_t length,
                         std::vector<uint32_t>* out) {
  if ((opcode != kOpGlobalGet && opcode != kOpGlobalSet) || length <= 1 ||
      static_cast<uint64_t>(offset) + length > module_bytes.size()) {
    return;
  }
  const std::span<const uint8_t> slice = module_bytes.subspan(offset, length);
  size_t pos = 1;
  uint32_t gi = 0;
  if (DecodeU32Leb(slice, &pos, &gi)) {
    out->push_back(gi);
  }
}

template <typename NoteTypeFn, typename NoteVtFn>
void NoteOpTypeRefs(std::span<const uint8_t> module_bytes, uint32_t opcode,
                    uint32_t offset, uint32_t length, NoteTypeFn&& note_type,
                    NoteVtFn&& note_vt) {
  if (static_cast<uint64_t>(offset) + length > module_bytes.size()) {
    return;
  }
  const std::span<const uint8_t> slice = module_bytes.subspan(offset, length);
  BlockTypeImmediate bimm;
  if (DecodeBlockTypeImmediate(slice, &bimm)) {
    if (bimm.is_sig_index) {
      note_type(bimm.sig_index);
    } else {
      note_vt(bimm.single_type);
    }
    return;
  }
  HeapTypeInstruction himm;
  if (DecodeHeapTypeInstruction(opcode, slice, &himm)) {
    note_vt(himm.target);
    return;
  }
  BrOnCastInstruction br_imm;
  if (DecodeBrOnCastInstruction(opcode, slice, &br_imm)) {
    note_vt(br_imm.src_type);
    note_vt(br_imm.target_type);
    return;
  }
  TypeIndexInstruction timm;
  if (DecodeTypeIndexInstruction(opcode, slice, &timm)) {
    note_type(timm.type_index);
    if (opcode == kOpArrayCopy && timm.has_second_index) {
      note_type(timm.second_index);
    }
    return;
  }
  uint32_t st_ti = 0;
  uint32_t st_fi = 0;
  if (DecodeStructFieldInstruction(opcode, slice, &st_ti, &st_fi)) {
    note_type(st_ti);
    return;
  }
  if (DecodeGcAtomicOrWaitInstruction(opcode, slice, &st_ti, &st_fi) !=
      GcAccessKind::kNone) {
    note_type(st_ti);
    return;
  }
  uint32_t fx_t0 = 0;
  uint32_t fx_t1 = 0;
  bool has_fx_t1 = false;
  if (DecodeWasmFxTypeIndices(opcode, slice, &fx_t0, &has_fx_t1, &fx_t1)) {
    note_type(fx_t0);
    if (has_fx_t1) {
      note_type(fx_t1);
    }
    return;
  }
  if (opcode == kOpSelectWithType) {
    size_t pos = 1;
    uint32_t count = 0;
    if (DecodeU32Leb(slice, &pos, &count)) {
      for (uint32_t vi = 0; vi < count; ++vi) {
        ValueType vt;
        if (!DecodeValueType(slice, &pos, &vt)) {
          break;
        }
        note_vt(vt);
      }
    }
    return;
  }
  if (opcode == kOpRefCastDescEq || opcode == kOpRefCastDescEqNull ||
      opcode == kOpRefCastNop) {
    size_t pos = EncodeOpcode(opcode).size();
    ValueType vt;
    if (pos < slice.size() && DecodeHeapType(slice, &pos, &vt)) {
      note_vt(vt);
    }
    return;
  }
  if (opcode == kOpStructNewDesc || opcode == kOpStructNewDefaultDesc ||
      opcode == kOpRefGetDesc) {
    size_t pos = EncodeOpcode(opcode).size();
    uint32_t ti = 0;
    if (pos < slice.size() && DecodeU32Leb(slice, &pos, &ti)) {
      note_type(ti);
    }
  }
}

}  // namespace

uint32_t MinKeptDefinedFunctions(std::span<const uint8_t> module_bytes,
                                 const ModuleAnalysis& analysis) {
  const uint32_t num_imp = analysis.num_imported_functions;
  const uint32_t num_def = analysis.num_defined_functions;
  if (num_def == 0 || analysis.functions.size() != num_def) {
    return num_def;
  }
  uint32_t min_def = 0;
  auto note_func = [&](uint32_t func_index) {
    if (func_index >= num_imp && func_index < analysis.num_functions) {
      min_def = std::max(min_def, func_index - num_imp + 1);
    }
  };
  for (const ExportInfo& exp : analysis.exports) {
    if (exp.kind == ImportExportKind::kFunction) {
      note_func(exp.index);
    }
  }
  for (uint32_t fi : analysis.declared_func_refs) {
    note_func(fi);
  }
  for (const TableInfo& tbl : analysis.tables) {
    for (const TableSlotInfo& slot : tbl.known_func_slots) {
      note_func(slot.func_index);
    }
  }
  if (const auto elem_payload =
          FindSectionPayload(module_bytes, analysis, kSectionElement)) {
    std::vector<uint32_t> elem_funcs;
    if (!ScanElementSectionRefs(*elem_payload, &elem_funcs, nullptr, nullptr)) {
      return num_def;
    }
    for (uint32_t fi : elem_funcs) {
      note_func(fi);
    }
  }
  if (const auto start_payload =
          FindSectionPayload(module_bytes, analysis, kSectionStart)) {
    size_t pos = 0;
    uint32_t start_func = 0;
    if (!DecodeU32Leb(*start_payload, &pos, &start_func) ||
        pos != start_payload->size()) {
      return num_def;
    }
    note_func(start_func);
  }

  // Collect direct function references for each defined function.
  std::vector<std::vector<uint32_t>> func_refs(num_def);
  std::vector<RawInstructionRef> gap_refs;
  for (uint32_t d = 0; d < num_def; ++d) {
    const FunctionAnalysis& fn = analysis.functions[d];
    const uint32_t fi = fn.index;
    if (fi + 1 < analysis.call_graph_offsets.size()) {
      const uint32_t begin = analysis.call_graph_offsets[fi];
      const uint32_t end = analysis.call_graph_offsets[fi + 1];
      for (uint32_t ei = begin;
           ei < end && ei < analysis.call_graph_edges.size(); ++ei) {
        func_refs[d].push_back(analysis.call_graph_edges[ei]);
      }
    }
    for (const InstructionRecord& inst : fn.instructions) {
      CollectOpFuncRefs(module_bytes, inst.opcode, inst.offset, inst.length,
                        &func_refs[d]);
    }
    for (const UnreachableGap& gap : fn.unreachable_gaps) {
      if (!ScanRawInstructions(module_bytes, gap.offset, gap.size, &gap_refs)) {
        return num_def;
      }
      for (const RawInstructionRef& raw : gap_refs) {
        CollectOpFuncRefs(module_bytes, raw.opcode, raw.offset, raw.length,
                          &func_refs[d]);
      }
    }
  }

  bool changed = true;
  while (changed) {
    changed = false;
    const uint32_t limit = min_def;
    for (uint32_t d = 0; d < limit; ++d) {
      for (uint32_t target : func_refs[d]) {
        const uint32_t prev = min_def;
        note_func(target);
        if (min_def > prev) {
          changed = true;
        }
      }
    }
  }
  return std::min(min_def, num_def);
}

bool TruncateDefinedFunctions(std::span<const uint8_t> module_bytes,
                              const ModuleAnalysis& analysis,
                              uint32_t keep_defined_count,
                              std::vector<uint8_t>* out_module,
                              std::string* error) {
  if (keep_defined_count >= analysis.num_defined_functions) {
    return SetError(error, "keep_defined_count must shrink defined functions");
  }
  const auto func_payload =
      FindSectionPayload(module_bytes, analysis, kSectionFunction);
  const auto code_payload =
      FindSectionPayload(module_bytes, analysis, kSectionCode);
  if (!func_payload.has_value() || !code_payload.has_value()) {
    return SetError(error, "missing function or code section");
  }
  ModuleEditPlan plan;
  if (keep_defined_count == 0) {
    plan.removals = {kSectionFunction, kSectionCode};
  } else {
    std::vector<uint8_t> new_func;
    if (!SliceVectorSectionPrefix(
            *func_payload, keep_defined_count,
            [](std::span<const uint8_t> bytes, size_t* pos) {
              uint32_t sig = 0;
              return DecodeU32Leb(bytes, pos, &sig);
            },
            &new_func, error)) {
      return false;
    }
    std::vector<uint8_t> new_code;
    if (!SliceVectorSectionPrefix(
            *code_payload, keep_defined_count,
            [](std::span<const uint8_t> bytes, size_t* pos) {
              uint32_t body_size = 0;
              if (!DecodeU32Leb(bytes, pos, &body_size) ||
                  body_size > bytes.size() - *pos) {
                return false;
              }
              *pos += body_size;
              return true;
            },
            &new_code, error)) {
      return false;
    }
    plan.replacements.push_back({kSectionFunction, std::move(new_func)});
    plan.replacements.push_back({kSectionCode, std::move(new_code)});
  }
  return ApplyModuleSectionEdits(module_bytes, analysis, plan, out_module,
                                 error);
}

uint32_t MinKeptDefinedGlobals(std::span<const uint8_t> module_bytes,
                               const ModuleAnalysis& analysis) {
  const uint32_t num_imp = CountImportedGlobals(analysis);
  const uint32_t num_def =
      static_cast<uint32_t>(analysis.globals.size()) - num_imp;
  if (num_def == 0) {
    return 0;
  }
  uint32_t min_def = 0;
  auto note_global = [&](uint32_t gi) {
    if (gi >= num_imp && gi < analysis.globals.size()) {
      min_def = std::max(min_def, gi - num_imp + 1);
    }
  };
  for (const ExportInfo& exp : analysis.exports) {
    if (exp.kind == ImportExportKind::kGlobal) {
      note_global(exp.index);
    }
  }
  std::vector<uint32_t> globals_used;
  std::vector<RawInstructionRef> gap_refs;
  for (const FunctionAnalysis& fn : analysis.functions) {
    for (const InstructionRecord& inst : fn.instructions) {
      CollectOpGlobalRefs(module_bytes, inst.opcode, inst.offset, inst.length,
                          &globals_used);
    }
    for (const UnreachableGap& gap : fn.unreachable_gaps) {
      if (!ScanRawInstructions(module_bytes, gap.offset, gap.size, &gap_refs)) {
        return num_def;
      }
      for (const RawInstructionRef& raw : gap_refs) {
        CollectOpGlobalRefs(module_bytes, raw.opcode, raw.offset, raw.length,
                            &globals_used);
      }
    }
  }
  for (uint32_t gi : globals_used) {
    note_global(gi);
  }
  globals_used.clear();

  // Scan table initializer expressions for `global.get`.
  if (const auto table_payload =
          FindSectionPayload(module_bytes, analysis, kSectionTable)) {
    std::vector<ParsedTableEntry> tables;
    if (!ParseTableSection(*table_payload, &tables)) {
      return num_def;
    }
    for (const ParsedTableEntry& tbl : tables) {
      if (!tbl.has_initializer) {
        continue;
      }
      if (!ScanConstExprRefs(tbl.init_expr, nullptr, &globals_used, nullptr)) {
        return num_def;
      }
    }
  }

  // Scan active data offsets and element offsets/item initializers.
  if (const auto data_payload =
          FindSectionPayload(module_bytes, analysis, kSectionData)) {
    if (!ScanDataSectionOffsets(*data_payload, &globals_used)) {
      return num_def;
    }
  }
  if (const auto elem_payload =
          FindSectionPayload(module_bytes, analysis, kSectionElement)) {
    if (!ScanElementSectionRefs(*elem_payload, nullptr, &globals_used,
                                nullptr)) {
      return num_def;
    }
  }
  for (uint32_t gi : globals_used) {
    note_global(gi);
  }

  // Expand through kept global initializer expressions.
  if (const auto glob_payload =
          FindSectionPayload(module_bytes, analysis, kSectionGlobal)) {
    std::vector<ParsedGlobalEntry> parsed_globals;
    if (!ParseGlobalSection(*glob_payload, &parsed_globals) ||
        parsed_globals.size() != num_def) {
      return num_def;
    }
    bool changed = true;
    while (changed) {
      changed = false;
      const uint32_t limit = min_def;
      for (uint32_t d = 0; d < limit; ++d) {
        globals_used.clear();
        if (!ScanConstExprRefs(parsed_globals[d].init_expr, nullptr,
                               &globals_used, nullptr)) {
          return num_def;
        }
        for (uint32_t gi : globals_used) {
          const uint32_t prev = min_def;
          note_global(gi);
          if (min_def > prev) {
            changed = true;
          }
        }
      }
    }
  }
  return std::min(min_def, num_def);
}

bool TruncateDefinedGlobals(std::span<const uint8_t> module_bytes,
                            const ModuleAnalysis& analysis,
                            uint32_t keep_defined_count,
                            std::vector<uint8_t>* out_module,
                            std::string* error) {
  const uint32_t num_imp = CountImportedGlobals(analysis);
  const uint32_t num_def =
      static_cast<uint32_t>(analysis.globals.size()) - num_imp;
  if (keep_defined_count >= num_def) {
    return SetError(error, "keep_defined_count must shrink defined globals");
  }
  const auto glob_payload =
      FindSectionPayload(module_bytes, analysis, kSectionGlobal);
  if (!glob_payload.has_value()) {
    return SetError(error, "missing global section");
  }
  ModuleEditPlan plan;
  if (keep_defined_count == 0) {
    plan.removals = {kSectionGlobal};
  } else {
    std::vector<uint8_t> new_glob;
    if (!SliceVectorSectionPrefix(
            *glob_payload, keep_defined_count,
            [](std::span<const uint8_t> bytes, size_t* pos) {
              ValueType vt;
              if (!DecodeValueType(bytes, pos, &vt) || *pos >= bytes.size() ||
                  bytes[*pos] > 0x3u) {
                return false;
              }
              ++(*pos);
              return SkipConstExpr(bytes, pos);
            },
            &new_glob, error)) {
      return false;
    }
    plan.replacements.push_back({kSectionGlobal, std::move(new_glob)});
  }
  return ApplyModuleSectionEdits(module_bytes, analysis, plan, out_module,
                                 error);
}

uint32_t MinKeptTypeRecGroups(std::span<const uint8_t> module_bytes,
                              const ModuleAnalysis& analysis) {
  const uint32_t total_groups =
      static_cast<uint32_t>(analysis.rec_groups.size());
  if (total_groups == 0 || analysis.types.empty()) {
    return total_groups;
  }
  std::vector<uint32_t> group_of(analysis.types.size(), 0);
  for (uint32_t gi = 0; gi < total_groups; ++gi) {
    const RecGroupInfo& rg = analysis.rec_groups[gi];
    for (uint32_t k = 0; k < rg.count; ++k) {
      if (rg.start + k < group_of.size()) {
        group_of[rg.start + k] = gi;
      }
    }
  }
  uint32_t min_groups = 0;
  auto note_type = [&](uint32_t ti) {
    if (ti < group_of.size()) {
      min_groups = std::max(min_groups, group_of[ti] + 1);
    }
  };
  auto note_vt = [&](const ValueType& vt) {
    if (vt.IsIndexedRef()) {
      note_type(vt.type_index);
    }
  };

  for (uint32_t sig : analysis.function_sig_indices) {
    note_type(sig);
  }
  for (const GlobalInfo& g : analysis.globals) {
    note_vt(g.type);
  }
  for (const TableInfo& tbl : analysis.tables) {
    note_vt(tbl.element_type);
  }
  for (const TagInfo& tag : analysis.tags) {
    note_type(tag.sig_index);
    for (const ValueType& p : tag.params) {
      note_vt(p);
    }
    for (const ValueType& r : tag.results) {
      note_vt(r);
    }
  }
  for (const ElemSegmentInfo& seg : analysis.elem_segments) {
    note_vt(seg.type);
  }
  if (const auto glob_payload =
          FindSectionPayload(module_bytes, analysis, kSectionGlobal)) {
    std::vector<ParsedGlobalEntry> globals;
    if (!ParseGlobalSection(*glob_payload, &globals)) {
      return total_groups;
    }
    for (const ParsedGlobalEntry& g : globals) {
      std::vector<uint32_t> types_used;
      if (!ScanConstExprRefs(g.init_expr, nullptr, nullptr, &types_used)) {
        return total_groups;
      }
      for (uint32_t ti : types_used) {
        note_type(ti);
      }
    }
  }
  if (const auto table_payload =
          FindSectionPayload(module_bytes, analysis, kSectionTable)) {
    std::vector<ParsedTableEntry> tables;
    if (!ParseTableSection(*table_payload, &tables)) {
      return total_groups;
    }
    for (const ParsedTableEntry& tbl : tables) {
      if (!tbl.has_initializer) {
        continue;
      }
      std::vector<uint32_t> types_used;
      if (!ScanConstExprRefs(tbl.init_expr, nullptr, nullptr, &types_used)) {
        return total_groups;
      }
      for (uint32_t ti : types_used) {
        note_type(ti);
      }
    }
  }
  if (const auto elem_payload =
          FindSectionPayload(module_bytes, analysis, kSectionElement)) {
    std::vector<uint32_t> types_used;
    if (!ScanElementSectionRefs(*elem_payload, nullptr, nullptr, &types_used)) {
      return total_groups;
    }
    for (uint32_t ti : types_used) {
      note_type(ti);
    }
  }

  std::vector<RawInstructionRef> gap_refs;
  for (const FunctionAnalysis& fn : analysis.functions) {
    for (const ValueType& vt : fn.locals) {
      note_vt(vt);
    }
    for (const ValueType& vt : fn.stack_pool) {
      note_vt(vt);
    }
    for (const InstructionRecord& inst : fn.instructions) {
      NoteOpTypeRefs(module_bytes, inst.opcode, inst.offset, inst.length,
                     note_type, note_vt);
    }
    for (const UnreachableGap& gap : fn.unreachable_gaps) {
      if (!ScanRawInstructions(module_bytes, gap.offset, gap.size, &gap_refs)) {
        return total_groups;
      }
      for (const RawInstructionRef& raw : gap_refs) {
        NoteOpTypeRefs(module_bytes, raw.opcode, raw.offset, raw.length,
                       note_type, note_vt);
      }
    }
  }

  // Propagate through fields, elements, signatures, supertypes, and
  // descriptors of kept recursion groups.
  bool changed = true;
  while (changed) {
    changed = false;
    if (min_groups == 0) {
      break;
    }
    const RecGroupInfo& last_rg = analysis.rec_groups[min_groups - 1];
    const uint32_t type_limit =
        std::min<uint32_t>(last_rg.start + last_rg.count,
                           static_cast<uint32_t>(analysis.types.size()));
    for (uint32_t ti = 0; ti < type_limit; ++ti) {
      const TypeDefInfo& td = analysis.types[ti];
      const uint32_t prev = min_groups;
      if (td.supertype != TypeDefInfo::kNoSupertype) {
        note_type(td.supertype);
      }
      if (td.has_descriptor &&
          td.descriptor_index != TypeDefInfo::kNoTypeIndex) {
        note_type(td.descriptor_index);
      }
      if (td.is_descriptor && td.describes_index != TypeDefInfo::kNoTypeIndex) {
        note_type(td.describes_index);
      }
      if (td.cont_sig_index != TypeDefInfo::kNoTypeIndex) {
        note_type(td.cont_sig_index);
      }
      for (const StructFieldInfo& f : td.fields) {
        note_vt(f.type);
      }
      if (td.kind == TypeDefKind::kArray) {
        note_vt(td.element_type);
      }
      for (const ValueType& p : td.params) {
        note_vt(p);
      }
      for (const ValueType& r : td.results) {
        note_vt(r);
      }
      if (min_groups > prev) {
        changed = true;
      }
    }
  }
  return std::min(min_groups, total_groups);
}

bool TruncateTypeRecGroups(std::span<const uint8_t> module_bytes,
                           const ModuleAnalysis& analysis,
                           uint32_t keep_group_count,
                           std::vector<uint8_t>* out_module,
                           std::string* error) {
  const uint32_t total_groups =
      static_cast<uint32_t>(analysis.rec_groups.size());
  if (keep_group_count >= total_groups) {
    return SetError(error, "keep_group_count must shrink recursion groups");
  }
  const auto type_payload =
      FindSectionPayload(module_bytes, analysis, kSectionType);
  if (!type_payload.has_value()) {
    return SetError(error, "missing type section");
  }
  ModuleEditPlan plan;
  if (keep_group_count == 0) {
    plan.removals = {kSectionType};
  } else {
    size_t pos = 0;
    uint32_t top_count = 0;
    if (!DecodeU32Leb(*type_payload, &pos, &top_count) ||
        top_count != total_groups) {
      return SetError(error, "type section rec group count mismatch");
    }
    std::vector<uint8_t> new_type;
    if (!SliceVectorSectionPrefix(
            *type_payload, keep_group_count,
            [error](std::span<const uint8_t> bytes, size_t* cursor) {
              if (*cursor >= bytes.size()) {
                return SetError(error, "unexpected end of type section");
              }
              uint32_t group_size = 1;
              if (bytes[*cursor] == kTypeCodeRec) {
                ++(*cursor);
                if (!DecodeU32Leb(bytes, cursor, &group_size) ||
                    group_size > kMaxParsedCount) {
                  return SetError(error, "failed to decode rec group size");
                }
              }
              ParsedTypeEntry tmp;
              for (uint32_t j = 0; j < group_size; ++j) {
                if (!DecodeTypeEntry(bytes, cursor, &tmp, error)) {
                  return false;
                }
              }
              return true;
            },
            &new_type, error)) {
      return false;
    }
    plan.replacements.push_back({kSectionType, std::move(new_type)});
  }
  return ApplyModuleSectionEdits(module_bytes, analysis, plan, out_module,
                                 error);
}

}  // namespace wasm
}  // namespace redline
