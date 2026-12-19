// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/wasm/invalid_edit.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "experimental/redline/wasm/module_edit.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/wire_builder.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {
namespace wasm {

namespace {

constexpr uint8_t kWasmMagicHeader[kWasmHeaderSize] = {0x00, 0x61, 0x73, 0x6d,
                                                       0x01, 0x00, 0x00, 0x00};
constexpr uint8_t kCompactImportByModule = 0x7f;
constexpr uint8_t kCompactImportByModuleAndType = 0x7e;
constexpr uint8_t kExternalExactFunction = 0x20;
constexpr uint32_t kMaxRttDepthPlusTwo = 65;

constexpr uint8_t kRawOpContNew = 0xe0;
constexpr uint32_t kRawOpArrayAtomicGet = 0xfe67u;
constexpr uint32_t kRawOpF16x8Splat = 0xfd120u;

constexpr auto kFaultTable = std::to_array<InvalidWasmSpec>({
    {InvalidWasmFault::kBadMagic, InvalidWasmCategory::kHeaderFraming,
     "bad-magic"},
    {InvalidWasmFault::kBadVersion, InvalidWasmCategory::kHeaderFraming,
     "bad-version"},
    {InvalidWasmFault::kTruncatedHeader, InvalidWasmCategory::kHeaderFraming,
     "truncated-header"},
    {InvalidWasmFault::kTruncatedSection, InvalidWasmCategory::kHeaderFraming,
     "truncated-section"},
    {InvalidWasmFault::kOverlongVarint, InvalidWasmCategory::kHeaderFraming,
     "overlong-varint"},
    {InvalidWasmFault::kZeroCodeWithTrailing,
     InvalidWasmCategory::kHeaderFraming, "zero-code-trailing"},
    {InvalidWasmFault::kBadSectionOrder, InvalidWasmCategory::kSectionOrdering,
     "bad-section-order"},
    {InvalidWasmFault::kDuplicateSection, InvalidWasmCategory::kSectionOrdering,
     "duplicate-section"},
    {InvalidWasmFault::kDataCountAfterCode,
     InvalidWasmCategory::kSectionOrdering, "datacount-after-code"},
    {InvalidWasmFault::kDataCountMismatch,
     InvalidWasmCategory::kSectionOrdering, "datacount-mismatch"},
    {InvalidWasmFault::kCodeCountMismatch,
     InvalidWasmCategory::kSectionOrdering, "code-count-mismatch"},
    {InvalidWasmFault::kMissingCodeSection,
     InvalidWasmCategory::kSectionOrdering, "missing-code-section"},
    {InvalidWasmFault::kBadSectionId, InvalidWasmCategory::kSectionOrdering,
     "bad-section-id"},
    {InvalidWasmFault::kTrailingSectionBytes,
     InvalidWasmCategory::kSectionOrdering, "trailing-section-bytes"},
    {InvalidWasmFault::kMalformedCompactImportByModule,
     InvalidWasmCategory::kImportExportLimits, "malformed-compact-import-mod"},
    {InvalidWasmFault::kMalformedCompactImportByModuleAndType,
     InvalidWasmCategory::kImportExportLimits,
     "malformed-compact-import-mod-type"},
    {InvalidWasmFault::kBadImportKind, InvalidWasmCategory::kImportExportLimits,
     "bad-import-kind"},
    {InvalidWasmFault::kImportOobType, InvalidWasmCategory::kImportExportLimits,
     "import-oob-type"},
    {InvalidWasmFault::kDuplicateExport,
     InvalidWasmCategory::kImportExportLimits, "duplicate-export"},
    {InvalidWasmFault::kBadExportKind, InvalidWasmCategory::kImportExportLimits,
     "bad-export-kind"},
    {InvalidWasmFault::kExactExportNotEnabled,
     InvalidWasmCategory::kImportExportLimits, "exact-export"},
    {InvalidWasmFault::kExportOobIndex,
     InvalidWasmCategory::kImportExportLimits, "export-oob-index"},
    {InvalidWasmFault::kBadMemoryLimits,
     InvalidWasmCategory::kImportExportLimits, "bad-memory-limits"},
    {InvalidWasmFault::kTooManyMemories,
     InvalidWasmCategory::kImportExportLimits, "too-many-memories"},
    {InvalidWasmFault::kSharedTableNonSharedElem,
     InvalidWasmCategory::kImportExportLimits, "shared-table-non-shared-elem"},
    {InvalidWasmFault::kTableNoInitNonDefaultable,
     InvalidWasmCategory::kImportExportLimits, "table-no-init-non-defaultable"},
    {InvalidWasmFault::kBranchHintDecreasingFunc,
     InvalidWasmCategory::kCustomMetadata, "branch-hint-decreasing-func"},
    {InvalidWasmFault::kBranchHintDecreasingOffset,
     InvalidWasmCategory::kCustomMetadata, "branch-hint-decreasing-offset"},
    {InvalidWasmFault::kBranchHintBadDataSize,
     InvalidWasmCategory::kCustomMetadata, "branch-hint-bad-size"},
    {InvalidWasmFault::kBranchHintBadDirection,
     InvalidWasmCategory::kCustomMetadata, "branch-hint-bad-dir"},
    {InvalidWasmFault::kBranchHintTrailingBytes,
     InvalidWasmCategory::kCustomMetadata, "branch-hint-trailing"},
    {InvalidWasmFault::kNameInvalidSubsectionId,
     InvalidWasmCategory::kCustomMetadata, "name-invalid-subsec"},
    {InvalidWasmFault::kNameTruncatedPayload,
     InvalidWasmCategory::kCustomMetadata, "name-truncated-payload"},
    {InvalidWasmFault::kNameInvalidUtf8, InvalidWasmCategory::kCustomMetadata,
     "name-invalid-utf8"},
    {InvalidWasmFault::kNameDecreasingFuncIndex,
     InvalidWasmCategory::kCustomMetadata, "name-decreasing-func"},
    {InvalidWasmFault::kStringRefNonZeroDeferred,
     InvalidWasmCategory::kCustomMetadata, "stringref-nonzero-deferred"},
    {InvalidWasmFault::kStringRefTruncatedLiteral,
     InvalidWasmCategory::kCustomMetadata, "stringref-truncated"},
    {InvalidWasmFault::kUnknownCustomTruncatedName,
     InvalidWasmCategory::kCustomMetadata, "custom-truncated-name"},
    {InvalidWasmFault::kBadTypeForm, InvalidWasmCategory::kTypesSubtyping,
     "bad-type-form"},
    {InvalidWasmFault::kSupertypeOob, InvalidWasmCategory::kTypesSubtyping,
     "supertype-oob"},
    {InvalidWasmFault::kExtendFinalType, InvalidWasmCategory::kTypesSubtyping,
     "extend-final-type"},
    {InvalidWasmFault::kExcessiveSubtypingDepth,
     InvalidWasmCategory::kTypesSubtyping, "excessive-subtype-depth"},
    {InvalidWasmFault::kStructSubFewerFields,
     InvalidWasmCategory::kTypesSubtyping, "struct-sub-fewer-fields"},
    {InvalidWasmFault::kStructSubMutFieldMismatch,
     InvalidWasmCategory::kTypesSubtyping, "struct-sub-mut-field-mismatch"},
    {InvalidWasmFault::kStructSubMutabilityMismatch,
     InvalidWasmCategory::kTypesSubtyping, "struct-sub-mutability-mismatch"},
    {InvalidWasmFault::kArraySubMutabilityMismatch,
     InvalidWasmCategory::kTypesSubtyping, "array-sub-mutability-mismatch"},
    {InvalidWasmFault::kFuncSubArityMismatch,
     InvalidWasmCategory::kTypesSubtyping, "func-sub-arity-mismatch"},
    {InvalidWasmFault::kFuncSubContravariantError,
     InvalidWasmCategory::kTypesSubtyping, "func-sub-contravariant-error"},
    {InvalidWasmFault::kFuncSubCovariantError,
     InvalidWasmCategory::kTypesSubtyping, "func-sub-covariant-error"},
    {InvalidWasmFault::kSubKindOrSharedMismatch,
     InvalidWasmCategory::kTypesSubtyping, "sub-kind-or-shared-mismatch"},
    {InvalidWasmFault::kBadDescriptorTarget,
     InvalidWasmCategory::kTypesSubtyping, "bad-descriptor-target"},
    {InvalidWasmFault::kNonConstArrayNewData,
     InvalidWasmCategory::kConstantExpressions, "non-const-array-new-data"},
    {InvalidWasmFault::kNonConstCall, InvalidWasmCategory::kConstantExpressions,
     "non-const-call"},
    {InvalidWasmFault::kConstExprStackMismatch,
     InvalidWasmCategory::kConstantExpressions, "const-expr-stack-mismatch"},
    {InvalidWasmFault::kConstExprMutableGlobalGet,
     InvalidWasmCategory::kConstantExpressions, "const-expr-mut-global-get"},
    {InvalidWasmFault::kConstExprDescriptorAllocError,
     InvalidWasmCategory::kConstantExpressions, "const-expr-desc-alloc-error"},
    {InvalidWasmFault::kUnflaggedWasmFxOpcode,
     InvalidWasmCategory::kFunctionBodies, "unflagged-wasmfx-opcode"},
    {InvalidWasmFault::kUnflaggedSharedOpcode,
     InvalidWasmCategory::kFunctionBodies, "unflagged-shared-opcode"},
    {InvalidWasmFault::kUnflaggedFp16Opcode,
     InvalidWasmCategory::kFunctionBodies, "unflagged-fp16-opcode"},
    {InvalidWasmFault::kMemArgBadAlign, InvalidWasmCategory::kFunctionBodies,
     "memarg-bad-align"},
    {InvalidWasmFault::kMemArgAcqRelOnNonAtomic,
     InvalidWasmCategory::kFunctionBodies, "memarg-acqrel-non-atomic"},
    {InvalidWasmFault::kMemArgBadRmwOrder, InvalidWasmCategory::kFunctionBodies,
     "memarg-bad-rmw-order"},
    {InvalidWasmFault::kMemArgOobIndex, InvalidWasmCategory::kFunctionBodies,
     "memarg-oob-index"},
    {InvalidWasmFault::kBodyStackMergeMismatch,
     InvalidWasmCategory::kFunctionBodies, "body-stack-merge-mismatch"},
    {InvalidWasmFault::kBodyBadBrDepth, InvalidWasmCategory::kFunctionBodies,
     "body-bad-br-depth"},
    {InvalidWasmFault::kBodyBadCastTarget, InvalidWasmCategory::kFunctionBodies,
     "body-bad-cast-target"},
    {InvalidWasmFault::kBodyBadCastDescEq, InvalidWasmCategory::kFunctionBodies,
     "body-bad-cast-desc-eq"},
    {InvalidWasmFault::kBodyLocalCountOverflow,
     InvalidWasmCategory::kFunctionBodies, "body-local-count-overflow"},
    {InvalidWasmFault::kBodyBadRethrowOrDelegate,
     InvalidWasmCategory::kFunctionBodies, "body-bad-rethrow-delegate"},
});

void AppendBytesCodeEntry(std::initializer_list<uint8_t> code,
                          std::vector<uint8_t>* out) {
  const std::vector<uint8_t> vec(code);
  EncodeCodeEntry({}, vec, out);
}

bool Fail(std::string* error, std::string msg) {
  if (error != nullptr) {
    *error = std::move(msg);
  }
  return false;
}

struct WireSection {
  uint8_t id = 0;
  std::vector<uint8_t> payload;
};

void AppendHeader(std::vector<uint8_t>* out) {
  out->assign(std::begin(kWasmMagicHeader), std::end(kWasmMagicHeader));
}

std::vector<uint8_t> AssembleSections(std::span<const WireSection> sections) {
  std::vector<uint8_t> out;
  AppendHeader(&out);
  for (const WireSection& sec : sections) {
    AppendSection(sec.id, sec.payload, &out);
  }
  return out;
}

bool HasValidHeader(std::span<const uint8_t> bytes) {
  if (bytes.size() < kWasmHeaderSize) {
    return false;
  }
  for (size_t i = 0; i < kWasmHeaderSize; ++i) {
    if (bytes[i] != kWasmMagicHeader[i]) {
      return false;
    }
  }
  return true;
}

bool DecodeRawSections(std::span<const uint8_t> bytes,
                       std::vector<WireSection>* out) {
  out->clear();
  if (!HasValidHeader(bytes)) {
    return false;
  }
  size_t pos = kWasmHeaderSize;
  while (pos < bytes.size()) {
    const uint8_t sec_id = bytes[pos++];
    uint32_t size = 0;
    if (!DecodeU32Leb(bytes, &pos, &size) || size > bytes.size() - pos) {
      return !out->empty();
    }
    WireSection sec;
    sec.id = sec_id;
    sec.payload.assign(bytes.begin() + static_cast<ptrdiff_t>(pos),
                       bytes.begin() + static_cast<ptrdiff_t>(pos + size));
    out->push_back(std::move(sec));
    pos += size;
  }
  return !out->empty();
}

size_t LastSectionByteSize(std::span<const uint8_t> bytes) {
  if (!HasValidHeader(bytes) || bytes.size() <= kWasmHeaderSize) {
    return 0;
  }
  size_t pos = kWasmHeaderSize;
  size_t last_start = pos;
  while (pos < bytes.size()) {
    last_start = pos;
    ++pos;  // section id
    uint32_t size = 0;
    if (!DecodeU32Leb(bytes, &pos, &size) || size > bytes.size() - pos) {
      return 0;
    }
    pos += size;
  }
  return bytes.size() - last_start;
}

int SectionRank(uint8_t id) {
  switch (id) {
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
      return 15;
  }
}

void InsertOrderedSection(std::vector<WireSection>* sections, uint8_t id,
                          std::vector<uint8_t> payload) {
  const int target_rank = SectionRank(id);
  size_t pos = sections->size();
  for (size_t i = 0; i < sections->size(); ++i) {
    const uint8_t cur_id = (*sections)[i].id;
    if (cur_id == kSectionCustom) {
      continue;
    }
    if (SectionRank(cur_id) > target_rank) {
      pos = i;
      break;
    }
  }
  sections->insert(sections->begin() + static_cast<ptrdiff_t>(pos),
                   WireSection{id, std::move(payload)});
}

std::vector<WireSection> MakeMinimalTwoFuncSections(bool with_throw_export) {
  std::vector<WireSection> secs;
  // Type 0: () -> ()
  std::vector<uint8_t> type_pl;
  EncodeU32Leb(1, &type_pl);
  EncodeFuncTypeBody({}, {}, &type_pl);
  secs.push_back({kSectionType, std::move(type_pl)});
  // Function 0, 1: type 0
  secs.push_back({kSectionFunction, {0x02, 0x00, 0x00}});
  if (with_throw_export) {
    std::vector<uint8_t> exp_pl;
    EncodeU32Leb(1, &exp_pl);
    EncodeExportEntry("f", kExternalFunction, 0, &exp_pl);
    secs.push_back({kSectionExport, std::move(exp_pl)});
  }
  // Code: two valid minimal bodies.
  std::vector<uint8_t> body0;
  if (with_throw_export) {
    AppendBytesCodeEntry({0x00, 0x0b}, &body0);
  } else {
    AppendBytesCodeEntry({0x0b}, &body0);
  }
  std::vector<uint8_t> body1;
  AppendBytesCodeEntry({0x0b}, &body1);
  std::vector<uint8_t> code_pl;
  EncodeU32Leb(2, &code_pl);
  AppendBytes(body0, &code_pl);
  AppendBytes(body1, &code_pl);
  secs.push_back({kSectionCode, std::move(code_pl)});
  return secs;
}

std::vector<uint8_t> MakeMinimalSingleFuncBody(std::span<const uint8_t> code) {
  std::vector<WireSection> secs;
  std::vector<uint8_t> type_pl;
  EncodeU32Leb(1, &type_pl);
  EncodeFuncTypeBody({}, {}, &type_pl);
  secs.push_back({kSectionType, std::move(type_pl)});
  secs.push_back({kSectionFunction, {0x01, 0x00}});
  std::vector<uint8_t> exp_pl;
  EncodeU32Leb(1, &exp_pl);
  EncodeExportEntry("f", kExternalFunction, 0, &exp_pl);
  secs.push_back({kSectionExport, std::move(exp_pl)});
  std::vector<uint8_t> body;
  EncodeCodeEntry({}, code, &body);
  std::vector<uint8_t> code_pl;
  EncodeU32Leb(1, &code_pl);
  AppendBytes(body, &code_pl);
  secs.push_back({kSectionCode, std::move(code_pl)});
  return AssembleSections(secs);
}

std::vector<uint8_t> BuildCustomPayload(std::string_view name,
                                        std::span<const uint8_t> body) {
  std::vector<uint8_t> pl;
  EncodeUtf8Name(name, &pl);
  AppendBytes(body, &pl);
  return pl;
}

bool AppendEntriesToCountedSection(std::span<const uint8_t> old_payload,
                                   uint32_t added_count,
                                   std::span<const uint8_t> extra_bytes,
                                   std::vector<uint8_t>* out_payload) {
  size_t pos = 0;
  uint32_t count = 0;
  if (!DecodeU32Leb(old_payload, &pos, &count)) {
    return false;
  }
  out_payload->clear();
  EncodeU32Leb(count + added_count, out_payload);
  out_payload->insert(out_payload->end(),
                      old_payload.begin() + static_cast<ptrdiff_t>(pos),
                      old_payload.end());
  AppendBytes(extra_bytes, out_payload);
  return true;
}

std::vector<WireSection> SeedOrMinimalSections(
    std::span<const uint8_t> module_bytes) {
  std::vector<WireSection> secs;
  if (DecodeRawSections(module_bytes, &secs)) {
    return secs;
  }
  return MakeMinimalTwoFuncSections(/*with_throw_export=*/false);
}

WireSection* FindFirstSection(std::vector<WireSection>* secs, uint8_t id) {
  for (WireSection& s : *secs) {
    if (s.id == id) {
      return &s;
    }
  }
  return nullptr;
}

void BuildTypeSubtypingPayload(InvalidWasmFault fault,
                               std::vector<uint8_t>* out_pl) {
  out_pl->clear();
  auto append_struct = [&](bool is_final, bool has_super, uint32_t super_idx,
                           bool is_shared,
                           std::span<const StructFieldInfo> fields) {
    if (has_super || !is_final) {
      out_pl->push_back(is_final ? kTypeCodeSubFinal : kTypeCodeSub);
      if (has_super) {
        EncodeU32Leb(1, out_pl);
        EncodeU32Leb(super_idx, out_pl);
      } else {
        EncodeU32Leb(0, out_pl);
      }
    }
    if (is_shared) {
      out_pl->push_back(kTypeCodeShared);
    }
    EncodeStructTypeBody(fields, out_pl);
  };
  auto append_array = [&](bool is_final, bool has_super, uint32_t super_idx,
                          ValueType elem, bool mut) {
    out_pl->push_back(is_final ? kTypeCodeSubFinal : kTypeCodeSub);
    if (has_super) {
      EncodeU32Leb(1, out_pl);
      EncodeU32Leb(super_idx, out_pl);
    } else {
      EncodeU32Leb(0, out_pl);
    }
    out_pl->push_back(kTypeCodeArray);
    EncodeValueType(elem, out_pl);
    out_pl->push_back(mut ? 0x01 : 0x00);
  };
  auto append_func = [&](bool is_final, bool has_super, uint32_t super_idx,
                         std::span<const ValueType> params,
                         std::span<const ValueType> results) {
    if (has_super || !is_final) {
      out_pl->push_back(is_final ? kTypeCodeSubFinal : kTypeCodeSub);
      if (has_super) {
        EncodeU32Leb(1, out_pl);
        EncodeU32Leb(super_idx, out_pl);
      } else {
        EncodeU32Leb(0, out_pl);
      }
    }
    EncodeFuncTypeBody(params, results, out_pl);
  };

  switch (fault) {
    case InvalidWasmFault::kBadTypeForm:
      EncodeU32Leb(1, out_pl);
      out_pl->push_back(0x44);
      break;
    case InvalidWasmFault::kSupertypeOob:
      EncodeU32Leb(1, out_pl);
      out_pl->push_back(kTypeCodeSub);
      EncodeU32Leb(1, out_pl);
      EncodeU32Leb(7, out_pl);
      EncodeFuncTypeBody({}, {}, out_pl);
      break;
    case InvalidWasmFault::kExtendFinalType:
      EncodeU32Leb(2, out_pl);
      EncodeFuncTypeBody({}, {}, out_pl);
      append_func(/*is_final=*/true, /*has_super=*/true, 0, {}, {});
      break;
    case InvalidWasmFault::kExcessiveSubtypingDepth:
      EncodeU32Leb(kMaxRttDepthPlusTwo, out_pl);
      append_struct(/*is_final=*/false, /*has_super=*/false, 0, false, {});
      for (uint32_t i = 1; i < kMaxRttDepthPlusTwo; ++i) {
        append_struct(/*is_final=*/false, /*has_super=*/true, i - 1, false, {});
      }
      break;
    case InvalidWasmFault::kStructSubFewerFields: {
      const std::array<StructFieldInfo, 2> two = {
          {{ValueType(ValueTypeKind::kI32), false},
           {ValueType(ValueTypeKind::kI32), false}}};
      const std::array<StructFieldInfo, 1> one = {
          {{ValueType(ValueTypeKind::kI32), false}}};
      EncodeU32Leb(2, out_pl);
      append_struct(false, false, 0, false, two);
      append_struct(true, true, 0, false, one);
      break;
    }
    case InvalidWasmFault::kStructSubMutFieldMismatch: {
      const std::array<StructFieldInfo, 1> f_super = {
          {{ValueType(ValueTypeKind::kAnyRef), true}}};
      const std::array<StructFieldInfo, 1> f_sub = {
          {{ValueType(ValueTypeKind::kEqRef), true}}};
      EncodeU32Leb(2, out_pl);
      append_struct(false, false, 0, false, f_super);
      append_struct(true, true, 0, false, f_sub);
      break;
    }
    case InvalidWasmFault::kStructSubMutabilityMismatch: {
      const std::array<StructFieldInfo, 1> f_super = {
          {{ValueType(ValueTypeKind::kI32), false}}};
      const std::array<StructFieldInfo, 1> f_sub = {
          {{ValueType(ValueTypeKind::kI32), true}}};
      EncodeU32Leb(2, out_pl);
      append_struct(false, false, 0, false, f_super);
      append_struct(true, true, 0, false, f_sub);
      break;
    }
    case InvalidWasmFault::kArraySubMutabilityMismatch:
      EncodeU32Leb(2, out_pl);
      append_array(false, false, 0, ValueType(ValueTypeKind::kI32), false);
      append_array(true, true, 0, ValueType(ValueTypeKind::kI32), true);
      break;
    case InvalidWasmFault::kFuncSubArityMismatch: {
      const std::array<ValueType, 1> p = {ValueType(ValueTypeKind::kI32)};
      EncodeU32Leb(2, out_pl);
      append_func(false, false, 0, p, {});
      append_func(true, true, 0, {}, {});
      break;
    }
    case InvalidWasmFault::kFuncSubContravariantError: {
      // Supertype takes anyref and subtype takes eqref.
      // Contravariance requires IsSubtypeOf(super_param, sub_param).
      const std::array<ValueType, 1> p_super = {
          ValueType(ValueTypeKind::kAnyRef)};
      const std::array<ValueType, 1> p_sub = {ValueType(ValueTypeKind::kEqRef)};
      EncodeU32Leb(2, out_pl);
      append_func(false, false, 0, p_super, {});
      append_func(true, true, 0, p_sub, {});
      break;
    }
    case InvalidWasmFault::kFuncSubCovariantError: {
      // Supertype returns eqref and subtype returns anyref.
      const std::array<ValueType, 1> r_super = {
          ValueType(ValueTypeKind::kEqRef)};
      const std::array<ValueType, 1> r_sub = {
          ValueType(ValueTypeKind::kAnyRef)};
      EncodeU32Leb(2, out_pl);
      append_func(false, false, 0, {}, r_super);
      append_func(true, true, 0, {}, r_sub);
      break;
    }
    case InvalidWasmFault::kSubKindOrSharedMismatch:
      EncodeU32Leb(2, out_pl);
      append_struct(false, false, 0, false, {});
      append_array(true, true, 0, ValueType(ValueTypeKind::kI32), false);
      break;
    case InvalidWasmFault::kBadDescriptorTarget:
      EncodeU32Leb(1, out_pl);
      out_pl->push_back(kTypeCodeRec);
      EncodeU32Leb(2, out_pl);
      out_pl->push_back(kTypeCodeDescriptor);
      EncodeU32Leb(1, out_pl);
      EncodeStructTypeBody({}, out_pl);
      // Type 1 omits `describes 0`, breaking reciprocal validation.
      EncodeStructTypeBody({}, out_pl);
      break;
    default:
      break;
  }
}

bool ApplyHeaderFraming(std::span<const uint8_t> module_bytes,
                        InvalidWasmFault fault, Random& rng,
                        std::vector<uint8_t>* out) {
  std::vector<uint8_t> base;
  if (HasValidHeader(module_bytes)) {
    base.assign(module_bytes.begin(), module_bytes.end());
  } else {
    base = AssembleSections(MakeMinimalTwoFuncSections(false));
  }
  switch (fault) {
    case InvalidWasmFault::kBadMagic: {
      const size_t idx = rng.Index(4);
      const uint8_t delta = static_cast<uint8_t>(rng.Range(1, 255));
      base[idx] ^= delta;
      *out = std::move(base);
      return true;
    }
    case InvalidWasmFault::kBadVersion: {
      const uint8_t bad_ver = static_cast<uint8_t>(rng.Range(2, 9));
      base[4] = bad_ver;
      base[5] = 0;
      base[6] = 0;
      base[7] = 0;
      *out = std::move(base);
      return true;
    }
    case InvalidWasmFault::kTruncatedHeader: {
      const size_t keep = static_cast<size_t>(rng.Range(0, 7));
      base.resize(keep);
      *out = std::move(base);
      return true;
    }
    case InvalidWasmFault::kTruncatedSection: {
      size_t last_sec_size = LastSectionByteSize(base);
      if (last_sec_size < 2) {
        base = AssembleSections(MakeMinimalTwoFuncSections(false));
        last_sec_size = LastSectionByteSize(base);
      }
      // Drop fewer bytes than the final section length so truncation stays
      // inside that section and never removes a whole trailing custom section.
      const size_t max_drop = std::min<size_t>(8, last_sec_size - 1);
      const size_t drop = static_cast<size_t>(
          rng.Range(1, static_cast<int>(std::max<size_t>(1, max_drop))));
      base.resize(base.size() - drop);
      *out = std::move(base);
      return true;
    }
    case InvalidWasmFault::kOverlongVarint: {
      AppendHeader(out);
      out->push_back(kSectionType);
      // 6-byte overlong LEB128 section length.
      constexpr uint8_t kOverlong[6] = {0x81, 0x80, 0x80, 0x80, 0x80, 0x00};
      AppendBytes(kOverlong, out);
      out->push_back(0x00);
      return true;
    }
    case InvalidWasmFault::kZeroCodeWithTrailing: {
      std::vector<WireSection> secs;
      std::vector<uint8_t> type_pl;
      EncodeU32Leb(1, &type_pl);
      EncodeFuncTypeBody({}, {}, &type_pl);
      secs.push_back({kSectionType, std::move(type_pl)});
      secs.push_back({kSectionFunction, {0x01, 0x00}});
      // Body entry contains a trailing byte after `end`.
      std::vector<uint8_t> body;
      AppendBytesCodeEntry({0x0b, 0x00}, &body);
      std::vector<uint8_t> code_pl;
      EncodeU32Leb(1, &code_pl);
      AppendBytes(body, &code_pl);
      secs.push_back({kSectionCode, std::move(code_pl)});
      *out = AssembleSections(secs);
      return true;
    }
    default:
      return false;
  }
}

bool ApplySectionOrdering(std::span<const uint8_t> module_bytes,
                          InvalidWasmFault fault, Random& rng,
                          std::vector<uint8_t>* out) {
  std::vector<WireSection> secs = SeedOrMinimalSections(module_bytes);
  switch (fault) {
    case InvalidWasmFault::kBadSectionOrder: {
      if (secs.size() >= 2 && secs.front().id != kSectionCustom &&
          secs[1].id != kSectionCustom) {
        std::swap(secs[0], secs[1]);
        *out = AssembleSections(secs);
        return true;
      }
      std::vector<WireSection> bad;
      bad.push_back({kSectionFunction, {0x01, 0x00}});
      std::vector<uint8_t> type_pl;
      EncodeU32Leb(1, &type_pl);
      EncodeFuncTypeBody({}, {}, &type_pl);
      bad.push_back({kSectionType, std::move(type_pl)});
      *out = AssembleSections(bad);
      return true;
    }
    case InvalidWasmFault::kDuplicateSection: {
      for (size_t i = 0; i < secs.size(); ++i) {
        if (secs[i].id != kSectionCustom) {
          WireSection dup = secs[i];
          secs.insert(secs.begin() + static_cast<ptrdiff_t>(i + 1),
                      std::move(dup));
          *out = AssembleSections(secs);
          return true;
        }
      }
      secs = MakeMinimalTwoFuncSections(false);
      secs.insert(secs.begin(), secs.front());
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kDataCountAfterCode: {
      secs = MakeMinimalTwoFuncSections(false);
      secs.push_back({kSectionDataCount, {0x00}});
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kDataCountMismatch: {
      secs = MakeMinimalTwoFuncSections(false);
      InsertOrderedSection(&secs, kSectionMemory, {0x01, 0x00, 0x01});
      InsertOrderedSection(&secs, kSectionDataCount, {0x02});
      std::vector<uint8_t> data_pl = {0x01, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x42};
      InsertOrderedSection(&secs, kSectionData, std::move(data_pl));
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kCodeCountMismatch: {
      WireSection* func_sec = FindFirstSection(&secs, kSectionFunction);
      WireSection* code_sec = FindFirstSection(&secs, kSectionCode);
      if (func_sec != nullptr && code_sec != nullptr) {
        size_t pos = 0;
        uint32_t count = 0;
        if (DecodeU32Leb(code_sec->payload, &pos, &count)) {
          std::vector<uint8_t> new_pl;
          EncodeU32Leb(count + 1, &new_pl);
          new_pl.insert(new_pl.end(),
                        code_sec->payload.begin() + static_cast<ptrdiff_t>(pos),
                        code_sec->payload.end());
          code_sec->payload = std::move(new_pl);
          *out = AssembleSections(secs);
          return true;
        }
      }
      secs = MakeMinimalTwoFuncSections(false);
      FindFirstSection(&secs, kSectionCode)->payload = {0x00};
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kMissingCodeSection: {
      bool erased = false;
      for (size_t i = 0; i < secs.size(); ++i) {
        if (secs[i].id == kSectionCode) {
          secs.erase(secs.begin() + static_cast<ptrdiff_t>(i));
          erased = true;
          break;
        }
      }
      if (!erased || FindFirstSection(&secs, kSectionFunction) == nullptr) {
        secs.clear();
        std::vector<uint8_t> type_pl;
        EncodeU32Leb(1, &type_pl);
        EncodeFuncTypeBody({}, {}, &type_pl);
        secs.push_back({kSectionType, std::move(type_pl)});
        secs.push_back({kSectionFunction, {0x01, 0x00}});
      }
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kBadSectionId: {
      const uint8_t bad_id = static_cast<uint8_t>(rng.Range(15, 127));
      AppendHeader(out);
      const std::array<uint8_t, 1> payload = {0x00};
      AppendSection(bad_id, payload, out);
      return true;
    }
    case InvalidWasmFault::kTrailingSectionBytes: {
      WireSection* sec = FindFirstSection(&secs, kSectionType);
      if (sec == nullptr) {
        secs = MakeMinimalTwoFuncSections(false);
        sec = &secs.front();
      }
      sec->payload.push_back(0x00);
      sec->payload.push_back(0x01);
      *out = AssembleSections(secs);
      return true;
    }
    default:
      return false;
  }
}

bool ApplyImportExportLimits(std::span<const uint8_t> module_bytes,
                             const ModuleAnalysis* analysis,
                             InvalidWasmFault fault, Random& rng,
                             std::vector<uint8_t>* out) {
  std::vector<WireSection> base_secs = SeedOrMinimalSections(module_bytes);
  switch (fault) {
    case InvalidWasmFault::kMalformedCompactImportByModule: {
      std::vector<WireSection> secs = MakeMinimalTwoFuncSections(false);
      std::vector<uint8_t> imp_pl;
      EncodeU32Leb(1, &imp_pl);
      EncodeUtf8Name("m", &imp_pl);
      if (rng.Chance(0.5)) {
        // Non-empty field name triggers unknown import kind on 0x7f.
        EncodeUtf8Name("f", &imp_pl);
        imp_pl.push_back(kCompactImportByModule);
      } else {
        // Valid header prefix, followed by nested compact kind marker.
        EncodeUtf8Name("", &imp_pl);
        imp_pl.push_back(kCompactImportByModule);
        EncodeU32Leb(1, &imp_pl);
        EncodeUtf8Name("f", &imp_pl);
        imp_pl.push_back(kCompactImportByModule);
      }
      InsertOrderedSection(&secs, kSectionImport, std::move(imp_pl));
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kMalformedCompactImportByModuleAndType: {
      std::vector<WireSection> secs = MakeMinimalTwoFuncSections(false);
      std::vector<uint8_t> imp_pl;
      EncodeU32Leb(1, &imp_pl);
      EncodeUtf8Name("m", &imp_pl);
      EncodeUtf8Name("", &imp_pl);
      imp_pl.push_back(kCompactImportByModuleAndType);
      imp_pl.push_back(kExternalFunction);
      EncodeU32Leb(99, &imp_pl);
      EncodeU32Leb(1, &imp_pl);
      EncodeUtf8Name("f", &imp_pl);
      InsertOrderedSection(&secs, kSectionImport, std::move(imp_pl));
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kBadImportKind: {
      std::vector<WireSection> secs = MakeMinimalTwoFuncSections(false);
      std::vector<uint8_t> imp_pl;
      EncodeU32Leb(1, &imp_pl);
      EncodeUtf8Name("m", &imp_pl);
      EncodeUtf8Name("f", &imp_pl);
      imp_pl.push_back(static_cast<uint8_t>(rng.Range(5, 31)));
      InsertOrderedSection(&secs, kSectionImport, std::move(imp_pl));
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kImportOobType: {
      std::vector<WireSection> secs = MakeMinimalTwoFuncSections(false);
      std::vector<uint8_t> imp_pl;
      EncodeU32Leb(1, &imp_pl);
      EncodeUtf8Name("m", &imp_pl);
      EncodeUtf8Name("f", &imp_pl);
      imp_pl.push_back(kExternalFunction);
      const uint32_t oob = analysis != nullptr ? analysis->num_types + 10 : 50u;
      EncodeU32Leb(oob, &imp_pl);
      InsertOrderedSection(&secs, kSectionImport, std::move(imp_pl));
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kDuplicateExport: {
      if (analysis != nullptr && !analysis->export_names.empty()) {
        if (WireSection* exp_sec =
                FindFirstSection(&base_secs, kSectionExport)) {
          std::vector<uint8_t> extra;
          const uint32_t fn_idx =
              !analysis->functions.empty() ? analysis->functions[0].index : 0;
          EncodeExportEntry(analysis->export_names[0], kExternalFunction,
                            fn_idx, &extra);
          std::vector<uint8_t> new_pl;
          if (AppendEntriesToCountedSection(exp_sec->payload, 1, extra,
                                            &new_pl)) {
            exp_sec->payload = std::move(new_pl);
            *out = AssembleSections(base_secs);
            return true;
          }
        }
      }
      std::vector<WireSection> secs = MakeMinimalTwoFuncSections(false);
      std::vector<uint8_t> exp_pl;
      EncodeU32Leb(2, &exp_pl);
      EncodeExportEntry("dup", kExternalFunction, 0, &exp_pl);
      EncodeExportEntry("dup", kExternalFunction, 1, &exp_pl);
      InsertOrderedSection(&secs, kSectionExport, std::move(exp_pl));
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kBadExportKind:
    case InvalidWasmFault::kExactExportNotEnabled:
    case InvalidWasmFault::kExportOobIndex: {
      std::vector<WireSection> secs = MakeMinimalTwoFuncSections(false);
      std::vector<uint8_t> exp_pl;
      EncodeU32Leb(1, &exp_pl);
      if (fault == InvalidWasmFault::kExactExportNotEnabled) {
        EncodeExportEntry("bad", kExternalExactFunction, 0, &exp_pl);
      } else if (fault == InvalidWasmFault::kBadExportKind) {
        EncodeExportEntry("bad", 0x07, 0, &exp_pl);
      } else {
        const std::array<uint8_t, 5> kinds = {kExternalFunction, kExternalTable,
                                              kExternalMemory, kExternalGlobal,
                                              kExternalTag};
        const uint8_t kind = kinds[rng.Index(kinds.size())];
        EncodeExportEntry("oob", kind, 999, &exp_pl);
      }
      InsertOrderedSection(&secs, kSectionExport, std::move(exp_pl));
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kBadMemoryLimits: {
      std::vector<WireSection> secs = MakeMinimalTwoFuncSections(false);
      std::vector<uint8_t> mem_pl;
      EncodeU32Leb(1, &mem_pl);
      const int64_t variant = rng.Range(0, 2);
      if (variant == 0) {
        // maximum < initial.
        AppendLimits(5, 2, /*is_64bit=*/false, /*is_shared=*/false, &mem_pl);
      } else if (variant == 1) {
        // shared without maximum.
        AppendLimits(1, std::nullopt, /*is_64bit=*/false, /*is_shared=*/true,
                     &mem_pl);
      } else {
        // initial > kSpecMaxMemory32Pages (65536).
        AppendLimits(70000, 70000, /*is_64bit=*/false, /*is_shared=*/false,
                     &mem_pl);
      }
      InsertOrderedSection(&secs, kSectionMemory, std::move(mem_pl));
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kTooManyMemories: {
      std::vector<WireSection> secs = MakeMinimalTwoFuncSections(false);
      if (rng.Chance(0.5)) {
        // Declared memory count exceeds kV8MaxWasmMemories (100000).
        std::vector<uint8_t> mem_pl;
        EncodeU32Leb(100001, &mem_pl);
        AppendLimits(1, 1, false, false, &mem_pl);
        InsertOrderedSection(&secs, kSectionMemory, std::move(mem_pl));
      } else {
        // 1 imported memory + 100000 declared hits imported+declared overflow.
        std::vector<uint8_t> imp_pl;
        EncodeU32Leb(1, &imp_pl);
        EncodeUtf8Name("m", &imp_pl);
        EncodeUtf8Name("mem", &imp_pl);
        imp_pl.push_back(kExternalMemory);
        AppendLimits(1, 1, false, false, &imp_pl);
        InsertOrderedSection(&secs, kSectionImport, std::move(imp_pl));
        std::vector<uint8_t> mem_pl;
        EncodeU32Leb(100000, &mem_pl);
        AppendLimits(1, 1, false, false, &mem_pl);
        InsertOrderedSection(&secs, kSectionMemory, std::move(mem_pl));
      }
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kSharedTableNonSharedElem: {
      std::vector<WireSection> secs = MakeMinimalTwoFuncSections(false);
      std::vector<uint8_t> tbl_pl;
      EncodeU32Leb(1, &tbl_pl);
      EncodeValueType(ValueType(ValueTypeKind::kFuncRef), &tbl_pl);
      AppendLimits(1, 1, /*is_64bit=*/false, /*is_shared=*/true, &tbl_pl);
      InsertOrderedSection(&secs, kSectionTable, std::move(tbl_pl));
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kTableNoInitNonDefaultable: {
      std::vector<WireSection> secs = MakeMinimalTwoFuncSections(false);
      std::vector<uint8_t> tbl_pl;
      EncodeU32Leb(1, &tbl_pl);
      // (ref func) is non-nullable, so missing initializer violates checks.
      ValueType non_null_func(ValueTypeKind::kFuncRef);
      non_null_func.nullable = false;
      EncodeValueType(non_null_func, &tbl_pl);
      AppendLimits(1, std::nullopt, /*is_64bit=*/false, /*is_shared=*/false,
                   &tbl_pl);
      InsertOrderedSection(&secs, kSectionTable, std::move(tbl_pl));
      *out = AssembleSections(secs);
      return true;
    }
    default:
      return false;
  }
}

bool ApplyCustomMetadata(std::span<const uint8_t> module_bytes,
                         const ModuleAnalysis* analysis, InvalidWasmFault fault,
                         std::vector<uint8_t>* out) {
  const bool force_throw_minimal =
      fault == InvalidWasmFault::kNameInvalidUtf8 ||
      fault == InvalidWasmFault::kNameDecreasingFuncIndex;
  std::vector<WireSection> secs;
  bool using_seed = false;
  if (!force_throw_minimal && analysis != nullptr &&
      analysis->functions.size() >= 2 &&
      DecodeRawSections(module_bytes, &secs)) {
    using_seed = true;
  } else {
    secs = MakeMinimalTwoFuncSections(force_throw_minimal);
  }
  const uint32_t fn0 = using_seed ? analysis->functions[0].index : 0;
  auto insert_before_code = [&](std::vector<uint8_t> custom_pl) {
    size_t pos = secs.size();
    for (size_t i = 0; i < secs.size(); ++i) {
      if (secs[i].id == kSectionCode) {
        pos = i;
        break;
      }
    }
    secs.insert(secs.begin() + static_cast<ptrdiff_t>(pos),
                WireSection{kSectionCustom, std::move(custom_pl)});
  };

  switch (fault) {
    case InvalidWasmFault::kBranchHintDecreasingFunc: {
      std::vector<uint8_t> body;
      EncodeU32Leb(2, &body);
      EncodeU32Leb(fn0, &body);
      EncodeU32Leb(0, &body);
      EncodeU32Leb(fn0, &body);
      EncodeU32Leb(0, &body);
      insert_before_code(BuildCustomPayload("metadata.code.branch_hint", body));
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kBranchHintDecreasingOffset: {
      std::vector<uint8_t> body;
      EncodeU32Leb(1, &body);
      EncodeU32Leb(fn0, &body);
      EncodeU32Leb(2, &body);
      EncodeU32Leb(10, &body);
      body.push_back(1);
      body.push_back(0);
      EncodeU32Leb(5, &body);
      body.push_back(1);
      body.push_back(1);
      insert_before_code(BuildCustomPayload("metadata.code.branch_hint", body));
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kBranchHintBadDataSize: {
      std::vector<uint8_t> body;
      EncodeU32Leb(1, &body);
      EncodeU32Leb(fn0, &body);
      EncodeU32Leb(1, &body);
      EncodeU32Leb(1, &body);
      body.push_back(2);  // Expected size 1.
      body.push_back(0);
      body.push_back(0);
      insert_before_code(BuildCustomPayload("metadata.code.branch_hint", body));
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kBranchHintBadDirection: {
      std::vector<uint8_t> body;
      EncodeU32Leb(1, &body);
      EncodeU32Leb(fn0, &body);
      EncodeU32Leb(1, &body);
      EncodeU32Leb(1, &body);
      body.push_back(1);
      body.push_back(2);  // Valid directions are 0 and 1.
      insert_before_code(BuildCustomPayload("metadata.code.branch_hint", body));
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kBranchHintTrailingBytes: {
      std::vector<uint8_t> body = {0x00, 0xaa};
      insert_before_code(BuildCustomPayload("metadata.code.branch_hint", body));
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kNameInvalidSubsectionId: {
      std::vector<uint8_t> body = {0x80, 0x01, 0x00};
      secs.push_back({kSectionCustom, BuildCustomPayload("name", body)});
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kNameTruncatedPayload: {
      // Subsection 1 declares 20 bytes while only 3 bytes remain.
      std::vector<uint8_t> body = {0x01, 0x14, 0x01, 0x00, 0x01};
      secs.push_back({kSectionCustom, BuildCustomPayload("name", body)});
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kNameInvalidUtf8: {
      std::vector<uint8_t> sub;
      EncodeU32Leb(1, &sub);
      EncodeU32Leb(fn0, &sub);
      EncodeU32Leb(2, &sub);
      sub.push_back(0xff);
      sub.push_back(0xfe);
      std::vector<uint8_t> body = {0x01};
      EncodeU32Leb(static_cast<uint32_t>(sub.size()), &body);
      AppendBytes(sub, &body);
      secs.push_back({kSectionCustom, BuildCustomPayload("name", body)});
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kNameDecreasingFuncIndex: {
      std::vector<uint8_t> sub;
      EncodeU32Leb(2, &sub);
      EncodeU32Leb(fn0 + 1, &sub);
      EncodeUtf8Name("b", &sub);
      EncodeU32Leb(fn0, &sub);
      EncodeUtf8Name("a", &sub);
      std::vector<uint8_t> body = {0x01};
      EncodeU32Leb(static_cast<uint32_t>(sub.size()), &body);
      AppendBytes(sub, &body);
      secs.push_back({kSectionCustom, BuildCustomPayload("name", body)});
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kStringRefNonZeroDeferred: {
      std::vector<uint8_t> sr_pl;
      EncodeU32Leb(1, &sr_pl);  // deferred byte must equal 0.
      EncodeU32Leb(0, &sr_pl);
      InsertOrderedSection(&secs, kSectionStringRef, std::move(sr_pl));
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kStringRefTruncatedLiteral: {
      std::vector<uint8_t> sr_pl;
      EncodeU32Leb(0, &sr_pl);
      EncodeU32Leb(1, &sr_pl);
      EncodeU32Leb(10, &sr_pl);
      sr_pl.push_back('a');
      sr_pl.push_back('b');
      InsertOrderedSection(&secs, kSectionStringRef, std::move(sr_pl));
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kUnknownCustomTruncatedName: {
      std::vector<uint8_t> pl;
      EncodeU32Leb(100, &pl);
      pl.push_back('x');
      pl.push_back('y');
      secs.push_back({kSectionCustom, std::move(pl)});
      *out = AssembleSections(secs);
      return true;
    }
    default:
      return false;
  }
}

bool ApplyTypesSubtyping(InvalidWasmFault fault, std::vector<uint8_t>* out) {
  std::vector<uint8_t> type_pl;
  BuildTypeSubtypingPayload(fault, &type_pl);
  if (type_pl.empty()) {
    return false;
  }
  std::vector<WireSection> minimal;
  minimal.push_back({kSectionType, std::move(type_pl)});
  *out = AssembleSections(minimal);
  return true;
}

bool ApplyConstantExpressions(InvalidWasmFault fault,
                              std::vector<uint8_t>* out) {
  std::vector<WireSection> secs;
  switch (fault) {
    case InvalidWasmFault::kNonConstArrayNewData: {
      std::vector<uint8_t> type_pl;
      EncodeU32Leb(1, &type_pl);
      type_pl.push_back(kTypeCodeArray);
      EncodeValueType(ValueType(ValueTypeKind::kI32), &type_pl);
      type_pl.push_back(0x01);
      secs.push_back({kSectionType, std::move(type_pl)});
      std::vector<uint8_t> glob_pl;
      EncodeU32Leb(1, &glob_pl);
      EncodeValueType(ValueType::IndexedRef(0, /*nullable=*/true), &glob_pl);
      glob_pl.push_back(0x00);  // immutable
      AppendI32Const(0, &glob_pl);
      AppendI32Const(0, &glob_pl);
      AppendOp(kOpArrayNewData, &glob_pl);
      EncodeU32Leb(0, &glob_pl);
      EncodeU32Leb(0, &glob_pl);
      AppendEnd(&glob_pl);
      secs.push_back({kSectionGlobal, std::move(glob_pl)});
      secs.push_back({kSectionDataCount, {0x01}});
      // Passive data segment [flags=0x01, len=4, 0..3].
      secs.push_back({kSectionData, {0x01, 0x01, 0x04, 1, 2, 3, 4}});
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kNonConstCall: {
      secs = MakeMinimalTwoFuncSections(false);
      // Replace Type 0 with () -> i32 so `call 0` would typecheck if allowed.
      std::vector<uint8_t> type_pl;
      EncodeU32Leb(1, &type_pl);
      const std::array<ValueType, 1> ret = {ValueType(ValueTypeKind::kI32)};
      EncodeFuncTypeBody({}, ret, &type_pl);
      FindFirstSection(&secs, kSectionType)->payload = std::move(type_pl);
      std::vector<uint8_t> glob_pl;
      EncodeU32Leb(1, &glob_pl);
      EncodeValueType(ValueType(ValueTypeKind::kI32), &glob_pl);
      glob_pl.push_back(0x00);
      AppendOp(kOpCall, &glob_pl);
      EncodeU32Leb(0, &glob_pl);
      AppendEnd(&glob_pl);
      InsertOrderedSection(&secs, kSectionGlobal, std::move(glob_pl));
      std::vector<uint8_t> b0;
      AppendBytesCodeEntry({0x41, 0x01, 0x0b}, &b0);
      std::vector<uint8_t> b1;
      AppendBytesCodeEntry({0x41, 0x02, 0x0b}, &b1);
      std::vector<uint8_t> code_pl;
      EncodeU32Leb(2, &code_pl);
      AppendBytes(b0, &code_pl);
      AppendBytes(b1, &code_pl);
      FindFirstSection(&secs, kSectionCode)->payload = std::move(code_pl);
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kConstExprStackMismatch: {
      std::vector<uint8_t> glob_pl;
      EncodeU32Leb(1, &glob_pl);
      EncodeValueType(ValueType(ValueTypeKind::kI64), &glob_pl);
      glob_pl.push_back(0x00);
      AppendI32Const(7, &glob_pl);
      AppendEnd(&glob_pl);
      secs.push_back({kSectionGlobal, std::move(glob_pl)});
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kConstExprMutableGlobalGet: {
      std::vector<uint8_t> glob_pl;
      EncodeU32Leb(2, &glob_pl);
      EncodeValueType(ValueType(ValueTypeKind::kI32), &glob_pl);
      glob_pl.push_back(0x01);  // mutable global 0
      AppendI32Const(0, &glob_pl);
      AppendEnd(&glob_pl);
      EncodeValueType(ValueType(ValueTypeKind::kI32), &glob_pl);
      glob_pl.push_back(0x00);  // immutable global 1 reading mutable global 0
      AppendOp(kOpGlobalGet, &glob_pl);
      EncodeU32Leb(0, &glob_pl);
      AppendEnd(&glob_pl);
      secs.push_back({kSectionGlobal, std::move(glob_pl)});
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kConstExprDescriptorAllocError: {
      std::vector<uint8_t> type_pl;
      EncodeU32Leb(1, &type_pl);
      type_pl.push_back(kTypeCodeRec);
      EncodeU32Leb(2, &type_pl);
      type_pl.push_back(kTypeCodeDescriptor);
      EncodeU32Leb(1, &type_pl);
      EncodeStructTypeBody({}, &type_pl);
      type_pl.push_back(kTypeCodeDescribes);
      EncodeU32Leb(0, &type_pl);
      EncodeStructTypeBody({}, &type_pl);
      secs.push_back({kSectionType, std::move(type_pl)});
      std::vector<uint8_t> glob_pl;
      EncodeU32Leb(1, &glob_pl);
      EncodeValueType(ValueType(ValueTypeKind::kAnyRef), &glob_pl);
      glob_pl.push_back(0x00);
      // `struct.new_desc 0` expects non-null descriptor ref on stack.
      AppendOp(kOpRefNull, &glob_pl);
      EncodeHeapType(ValueType::IndexedRef(1, /*nullable=*/false), &glob_pl);
      AppendOp(kOpStructNewDesc, &glob_pl);
      EncodeU32Leb(0, &glob_pl);
      AppendEnd(&glob_pl);
      secs.push_back({kSectionGlobal, std::move(glob_pl)});
      *out = AssembleSections(secs);
      return true;
    }
    default:
      return false;
  }
}

bool ReturnsSingleV128(const FunctionAnalysis& fn) {
  return fn.results.size() == 1 && fn.results[0].kind == ValueTypeKind::kV128;
}

bool TryPatchSeedBody(std::span<const uint8_t> module_bytes,
                      const ModuleAnalysis* analysis,
                      std::span<const uint8_t> new_body, Random& rng,
                      size_t max_bytes, std::vector<uint8_t>* out,
                      bool reject_single_v128_result = false) {
  if (analysis == nullptr || analysis->functions.empty() ||
      module_bytes.size() > max_bytes) {
    return false;
  }
  std::vector<uint32_t> eligible_indices;
  eligible_indices.reserve(analysis->functions.size());
  for (const FunctionAnalysis& fn : analysis->functions) {
    if (reject_single_v128_result && ReturnsSingleV128(fn)) {
      continue;
    }
    eligible_indices.push_back(fn.index);
  }
  if (eligible_indices.empty()) {
    return false;
  }
  const uint32_t fn_idx = eligible_indices[rng.Index(eligible_indices.size())];
  std::string err;
  const std::array<uint32_t, 1> fn_ids = {fn_idx};
  if (!ReplaceFunctionBodies(module_bytes, *analysis, fn_ids, new_body, out,
                             &err)) {
    return false;
  }
  return out->size() <= max_bytes;
}

bool ApplyFunctionBody(std::span<const uint8_t> module_bytes,
                       const ModuleAnalysis* analysis, InvalidWasmFault fault,
                       Random& rng, size_t max_bytes,
                       std::vector<uint8_t>* out) {
  // Build the body bytecode for faults that work on a plain `() -> ()` body.
  auto make_code_entry = [&](std::span<const uint8_t> code) {
    std::vector<uint8_t> body;
    EncodeU32Leb(0, &body);  // 0 local groups
    AppendBytes(code, &body);
    return body;
  };
  auto build_mem_body_module = [&](std::span<const uint8_t> code) {
    if (analysis != nullptr && analysis->num_memories > 0) {
      std::vector<uint8_t> patched;
      if (TryPatchSeedBody(module_bytes, analysis, make_code_entry(code), rng,
                           max_bytes, &patched)) {
        *out = std::move(patched);
        return true;
      }
    }
    std::vector<WireSection> secs;
    std::vector<uint8_t> type_pl;
    EncodeU32Leb(1, &type_pl);
    EncodeFuncTypeBody({}, {}, &type_pl);
    secs.push_back({kSectionType, std::move(type_pl)});
    secs.push_back({kSectionFunction, {0x01, 0x00}});
    secs.push_back({kSectionMemory, {0x01, 0x00, 0x01}});
    std::vector<uint8_t> exp_pl;
    EncodeU32Leb(1, &exp_pl);
    EncodeExportEntry("f", kExternalFunction, 0, &exp_pl);
    secs.push_back({kSectionExport, std::move(exp_pl)});
    std::vector<uint8_t> body;
    EncodeCodeEntry({}, code, &body);
    std::vector<uint8_t> code_pl;
    EncodeU32Leb(1, &code_pl);
    AppendBytes(body, &code_pl);
    secs.push_back({kSectionCode, std::move(code_pl)});
    *out = AssembleSections(secs);
    return true;
  };

  std::vector<uint8_t> code;
  switch (fault) {
    case InvalidWasmFault::kUnflaggedWasmFxOpcode: {
      // `ref.null nofunc` (`0xd0 0x73`), `cont.new 0` (`0xe0 0x00`), `end`.
      code = {0xd0, 0x73, kRawOpContNew, 0x00, 0x0b};
      if (TryPatchSeedBody(module_bytes, analysis, make_code_entry(code), rng,
                           max_bytes, out)) {
        return true;
      }
      *out = MakeMinimalSingleFuncBody(code);
      return true;
    }
    case InvalidWasmFault::kUnflaggedSharedOpcode: {
      AppendOp(kRawOpArrayAtomicGet, &code);
      code.push_back(0x00);
      code.push_back(0x00);
      AppendEnd(&code);
      if (TryPatchSeedBody(module_bytes, analysis, make_code_entry(code), rng,
                           max_bytes, out)) {
        return true;
      }
      *out = MakeMinimalSingleFuncBody(code);
      return true;
    }
    case InvalidWasmFault::kUnflaggedFp16Opcode: {
      AppendF32Const(0.0f, &code);
      AppendOp(kRawOpF16x8Splat, &code);
      // Leave `v128` on stack so non-`v128` results fail even with fp16 on.
      AppendEnd(&code);
      if (TryPatchSeedBody(module_bytes, analysis, make_code_entry(code), rng,
                           max_bytes, out,
                           /*reject_single_v128_result=*/true)) {
        return true;
      }
      *out = MakeMinimalSingleFuncBody(code);
      return true;
    }
    case InvalidWasmFault::kMemArgBadAlign: {
      AppendI32Const(0, &code);
      AppendMemArgOpcode(kOpI32LoadMem, /*align_log2=*/4, /*mem_index=*/0, 0,
                         &code);
      AppendOp(kOpDrop, &code);
      AppendEnd(&code);
      return build_mem_body_module(code);
    }
    case InvalidWasmFault::kMemArgAcqRelOnNonAtomic: {
      AppendI32Const(0, &code);
      AppendOp(kOpI32LoadMem, &code);
      code.push_back(0x12);  // acqrel bit 0x10 is invalid on non-atomic load
      code.push_back(0x00);
      AppendOp(kOpDrop, &code);
      AppendEnd(&code);
      return build_mem_body_module(code);
    }
    case InvalidWasmFault::kMemArgBadRmwOrder: {
      AppendOp(kOpAtomicFence, &code);
      code.push_back(0x02);  // invalid AtomicMemoryOrder value 2
      AppendEnd(&code);
      if (TryPatchSeedBody(module_bytes, analysis, make_code_entry(code), rng,
                           max_bytes, out)) {
        return true;
      }
      *out = MakeMinimalSingleFuncBody(code);
      return true;
    }
    case InvalidWasmFault::kMemArgOobIndex: {
      AppendI32Const(0, &code);
      AppendMemArgOpcode(kOpI32LoadMem, /*align_log2=*/2, /*mem_index=*/99, 0,
                         &code);
      AppendOp(kOpDrop, &code);
      AppendEnd(&code);
      return build_mem_body_module(code);
    }
    case InvalidWasmFault::kBodyStackMergeMismatch: {
      AppendOp(kOpBlock, &code);
      code.push_back(0x7f);  // (result i32)
      AppendI64Const(1, &code);
      AppendOp(kOpBr, &code);
      code.push_back(0x00);
      AppendEnd(&code);
      AppendOp(kOpDrop, &code);
      AppendEnd(&code);
      if (TryPatchSeedBody(module_bytes, analysis, make_code_entry(code), rng,
                           max_bytes, out)) {
        return true;
      }
      *out = MakeMinimalSingleFuncBody(code);
      return true;
    }
    case InvalidWasmFault::kBodyBadBrDepth: {
      AppendOp(kOpBr, &code);
      EncodeU32Leb(99, &code);
      AppendEnd(&code);
      if (TryPatchSeedBody(module_bytes, analysis, make_code_entry(code), rng,
                           max_bytes, out)) {
        return true;
      }
      *out = MakeMinimalSingleFuncBody(code);
      return true;
    }
    case InvalidWasmFault::kBodyBadCastTarget: {
      if (rng.Chance(0.5)) {
        // Non-reference i32 value fed to `ref.cast any`.
        AppendI32Const(0, &code);
        AppendOp(kOpRefCast, &code);
        code.push_back(0x6e);  // any
      } else {
        // OOB type index 999 in `ref.cast`.
        code.push_back(0xd0);
        code.push_back(0x71);  // ref.null none
        AppendOp(kOpRefCast, &code);
        EncodeHeapType(ValueType::IndexedRef(999, /*nullable=*/false), &code);
      }
      AppendOp(kOpDrop, &code);
      AppendEnd(&code);
      if (TryPatchSeedBody(module_bytes, analysis, make_code_entry(code), rng,
                           max_bytes, out)) {
        return true;
      }
      *out = MakeMinimalSingleFuncBody(code);
      return true;
    }
    case InvalidWasmFault::kBodyBadCastDescEq: {
      std::vector<WireSection> secs;
      std::vector<uint8_t> type_pl;
      EncodeU32Leb(2, &type_pl);
      type_pl.push_back(kTypeCodeRec);
      EncodeU32Leb(2, &type_pl);
      type_pl.push_back(kTypeCodeDescriptor);
      EncodeU32Leb(1, &type_pl);
      EncodeStructTypeBody({}, &type_pl);
      type_pl.push_back(kTypeCodeDescribes);
      EncodeU32Leb(0, &type_pl);
      EncodeStructTypeBody({}, &type_pl);
      EncodeFuncTypeBody({}, {}, &type_pl);  // type 2: () -> ()
      secs.push_back({kSectionType, std::move(type_pl)});
      secs.push_back({kSectionFunction, {0x01, 0x02}});
      std::vector<uint8_t> exp_pl;
      EncodeU32Leb(1, &exp_pl);
      EncodeExportEntry("f", kExternalFunction, 0, &exp_pl);
      secs.push_back({kSectionExport, std::move(exp_pl)});
      code.push_back(0xd0);
      code.push_back(0x6e);      // ref.null any
      AppendI32Const(0, &code);  // wrong descriptor operand type (i32)
      AppendOp(kOpRefCastDescEq, &code);
      EncodeHeapType(ValueType::IndexedRef(0, /*nullable=*/false), &code);
      AppendOp(kOpDrop, &code);
      AppendEnd(&code);
      std::vector<uint8_t> body;
      EncodeCodeEntry({}, code, &body);
      std::vector<uint8_t> code_pl;
      EncodeU32Leb(1, &code_pl);
      AppendBytes(body, &code_pl);
      secs.push_back({kSectionCode, std::move(code_pl)});
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kBodyLocalCountOverflow: {
      std::vector<uint8_t> body;
      EncodeU32Leb(1, &body);
      EncodeU32Leb(60000, &body);  // Exceeds kV8MaxWasmFunctionLocals (50000).
      EncodeValueType(ValueType(ValueTypeKind::kI32), &body);
      AppendEnd(&body);
      if (TryPatchSeedBody(module_bytes, analysis, body, rng, max_bytes, out)) {
        return true;
      }
      std::vector<WireSection> secs;
      std::vector<uint8_t> type_pl;
      EncodeU32Leb(1, &type_pl);
      EncodeFuncTypeBody({}, {}, &type_pl);
      secs.push_back({kSectionType, std::move(type_pl)});
      secs.push_back({kSectionFunction, {0x01, 0x00}});
      std::vector<uint8_t> code_pl;
      EncodeU32Leb(1, &code_pl);
      EncodeU32Leb(static_cast<uint32_t>(body.size()), &code_pl);
      AppendBytes(body, &code_pl);
      secs.push_back({kSectionCode, std::move(code_pl)});
      *out = AssembleSections(secs);
      return true;
    }
    case InvalidWasmFault::kBodyBadRethrowOrDelegate: {
      AppendOp(kOpTry, &code);
      code.push_back(0x40);  // void block
      AppendOp(kOpCatchAll, &code);
      AppendOp(kOpRethrow, &code);
      EncodeU32Leb(5, &code);  // OOB rethrow depth
      AppendEnd(&code);
      AppendEnd(&code);
      if (TryPatchSeedBody(module_bytes, analysis, make_code_entry(code), rng,
                           max_bytes, out)) {
        return true;
      }
      *out = MakeMinimalSingleFuncBody(code);
      return true;
    }
    default:
      return false;
  }
}

InvalidWasmCategory CategoryOfFault(InvalidWasmFault fault) {
  for (const InvalidWasmSpec& spec : kFaultTable) {
    if (spec.fault == fault) {
      return spec.category;
    }
  }
  return InvalidWasmCategory::kHeaderFraming;
}

}  // namespace

std::span<const InvalidWasmSpec> AllInvalidWasmFaults() { return kFaultTable; }

std::string_view InvalidWasmFaultName(InvalidWasmFault fault) {
  for (const InvalidWasmSpec& spec : kFaultTable) {
    if (spec.fault == fault) {
      return spec.name;
    }
  }
  return "unknown";
}

bool BuildInvalidWasmModule(std::span<const uint8_t> module_bytes,
                            const ModuleAnalysis* analysis,
                            InvalidWasmFault fault, Random& rng,
                            size_t max_bytes, std::vector<uint8_t>* out_module,
                            std::string* error) {
  if (out_module == nullptr) {
    return Fail(error, "out_module must not be null");
  }
  std::vector<uint8_t> candidate;
  bool ok = false;
  switch (CategoryOfFault(fault)) {
    case InvalidWasmCategory::kHeaderFraming:
      ok = ApplyHeaderFraming(module_bytes, fault, rng, &candidate);
      break;
    case InvalidWasmCategory::kSectionOrdering:
      ok = ApplySectionOrdering(module_bytes, fault, rng, &candidate);
      break;
    case InvalidWasmCategory::kImportExportLimits:
      ok = ApplyImportExportLimits(module_bytes, analysis, fault, rng,
                                   &candidate);
      break;
    case InvalidWasmCategory::kCustomMetadata:
      ok = ApplyCustomMetadata(module_bytes, analysis, fault, &candidate);
      break;
    case InvalidWasmCategory::kTypesSubtyping:
      ok = ApplyTypesSubtyping(fault, &candidate);
      break;
    case InvalidWasmCategory::kConstantExpressions:
      ok = ApplyConstantExpressions(fault, &candidate);
      break;
    case InvalidWasmCategory::kFunctionBodies:
      ok = ApplyFunctionBody(module_bytes, analysis, fault, rng, max_bytes,
                             &candidate);
      break;
  }
  if (!ok) {
    return Fail(error, "invalid wasm fault edit failed");
  }
  if (candidate.size() > max_bytes) {
    return Fail(error, "invalid wasm module exceeds max_bytes");
  }
  *out_module = std::move(candidate);
  return true;
}

bool MutateIntoInvalidWasmModule(std::span<const uint8_t> module_bytes,
                                 const ModuleAnalysis* analysis, Random& rng,
                                 size_t max_bytes,
                                 std::vector<uint8_t>* out_module,
                                 InvalidWasmFault* out_fault,
                                 std::string* error) {
  constexpr std::array<InvalidWasmCategory, 7> kCategories = {
      InvalidWasmCategory::kHeaderFraming,
      InvalidWasmCategory::kSectionOrdering,
      InvalidWasmCategory::kImportExportLimits,
      InvalidWasmCategory::kCustomMetadata,
      InvalidWasmCategory::kTypesSubtyping,
      InvalidWasmCategory::kConstantExpressions,
      InvalidWasmCategory::kFunctionBodies,
  };
  const InvalidWasmCategory cat = kCategories[rng.Index(kCategories.size())];
  std::array<InvalidWasmFault, kFaultTable.size()> matching{};
  size_t match_count = 0;
  for (const InvalidWasmSpec& spec : kFaultTable) {
    if (spec.category == cat) {
      matching[match_count++] = spec.fault;
    }
  }
  const InvalidWasmFault chosen = matching[rng.Index(match_count)];
  if (!BuildInvalidWasmModule(module_bytes, analysis, chosen, rng, max_bytes,
                              out_module, error)) {
    return false;
  }
  if (out_fault != nullptr) {
    *out_fault = chosen;
  }
  return true;
}

}  // namespace wasm
}  // namespace redline
