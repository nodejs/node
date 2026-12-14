// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/mutators/wasm_module_edit_gaps.h"

#include <algorithm>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/values.h"
#include "experimental/redline/wasm/wire_builder.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {
namespace wasm_module_edit {

namespace {

using wasm::AppendEnd;
using wasm::AppendI32Const;
using wasm::AppendI64Const;
using wasm::AppendOp;
using wasm::CustomSectionInsert;
using wasm::EncodeExportEntry;
using wasm::EncodeFuncTypeBody;
using wasm::EncodeHeapType;
using wasm::EncodeI32Leb;
using wasm::EncodeLimits;
using wasm::EncodeStorageType;
using wasm::EncodeStructTypeBody;
using wasm::EncodeU32Leb;
using wasm::EncodeUtf8Name;
using wasm::EncodeValueType;
using wasm::FunctionAnalysis;
using wasm::kExternalFunction;
using wasm::kExternalGlobal;
using wasm::kOpAnyConvertExtern;
using wasm::kOpArrayCopy;
using wasm::kOpArrayFill;
using wasm::kOpArrayInitData;
using wasm::kOpArrayInitElem;
using wasm::kOpArrayLen;
using wasm::kOpArrayNewData;
using wasm::kOpArrayNewDefault;
using wasm::kOpArrayNewElem;
using wasm::kOpArrayNewFixed;
using wasm::kOpArraySet;
using wasm::kOpBlock;
using wasm::kOpBrIf;
using wasm::kOpBrOnCast;
using wasm::kOpBrOnCastFail;
using wasm::kOpCallRef;
using wasm::kOpCatch;
using wasm::kOpCatchAll;
using wasm::kOpDataDrop;
using wasm::kOpDelegate;
using wasm::kOpDrop;
using wasm::kOpElemDrop;
using wasm::kOpElse;
using wasm::kOpEnd;
using wasm::kOpExternConvertAny;
using wasm::kOpGlobalGet;
using wasm::kOpI31GetS;
using wasm::kOpI31GetU;
using wasm::kOpI32Const;
using wasm::kOpI64Add128;
using wasm::kOpI64Const;
using wasm::kOpI64MulWideS;
using wasm::kOpI64MulWideU;
using wasm::kOpI64Sub128;
using wasm::kOpIf;
using wasm::kOpLocalGet;
using wasm::kOpLocalSet;
using wasm::kOpLocalTee;
using wasm::kOpMemoryCopy;
using wasm::kOpMemoryFill;
using wasm::kOpMemoryInit;
using wasm::kOpRefCast;
using wasm::kOpRefCastDescEq;
using wasm::kOpRefFunc;
using wasm::kOpRefGetDesc;
using wasm::kOpRefI31;
using wasm::kOpRefNull;
using wasm::kOpRefTest;
using wasm::kOpRethrow;
using wasm::kOpStringAsIter;
using wasm::kOpStringAsWtf16;
using wasm::kOpStringAsWtf8;
using wasm::kOpStringConst;
using wasm::kOpStringFromCodePoint;
using wasm::kOpStructNew;
using wasm::kOpStructNewDefault;
using wasm::kOpStructNewDefaultDesc;
using wasm::kOpStructNewDesc;
using wasm::kOpTableCopy;
using wasm::kOpTableInit;
using wasm::kOpThrow;
using wasm::kOpTry;
using wasm::kTypeCodeArray;
using wasm::kTypeCodeDescribes;
using wasm::kTypeCodeDescriptor;
using wasm::kTypeCodeRec;
using wasm::kTypeCodeStruct;
using wasm::kTypeCodeSub;
using wasm::ModuleAnalysis;
using wasm::ModuleEditPlan;
using wasm::SectionInfo;
using wasm::StringRefArrayKind;
using wasm::StringRefImmKind;
using wasm::StructFieldInfo;
using wasm::SynthStringRefOpcode;
using wasm::TypeDefInfo;
using wasm::TypeDefKind;
using wasm::ValueType;
using wasm::ValueTypeKind;
using wasm::VectorSectionAppend;

constexpr uint8_t kVoidBlockType = 0x40;
constexpr uint8_t kI32Code = 0x7f;

std::string UniqueExportName(const ModuleAnalysis& analysis, const char* prefix,
                             uint32_t hint_index) {
  std::unordered_set<std::string> existing(analysis.export_names.begin(),
                                           analysis.export_names.end());
  for (uint32_t suffix = 0; suffix < 10000; ++suffix) {
    std::string candidate =
        suffix == 0 ? StringPrintf("%s%u", prefix, hint_index)
                    : StringPrintf("%s%u_%u", prefix, hint_index, suffix);
    if (existing.count(candidate) == 0) {
      return candidate;
    }
  }
  return StringPrintf("%s%u_x", prefix, hint_index);
}

bool HasCustomSectionNamed(const ModuleAnalysis& analysis,
                           std::string_view name) {
  return std::ranges::find(analysis.custom_section_names, name) !=
         analysis.custom_section_names.end();
}

void AppendExportedFunc(const ModuleAnalysis& analysis,
                        const GapEditLimits& limits, uint32_t sig_idx,
                        std::span<const ValueType> locals,
                        std::span<const uint8_t> code, const char* export_tag,
                        uint32_t func_idx, ModuleEditPlan* plan,
                        bool add_decl_elem = false) {
  std::vector<uint8_t> code_entry;
  if (!wasm::EncodeCodeEntry(locals, code, &code_entry)) {
    return;
  }
  std::vector<uint8_t> func_entry;
  EncodeU32Leb(sig_idx, &func_entry);
  plan->appends.push_back(
      VectorSectionAppend{wasm::kSectionFunction, 1, std::move(func_entry)});
  plan->appends.push_back(
      VectorSectionAppend{wasm::kSectionCode, 1, std::move(code_entry)});

  if (add_decl_elem &&
      analysis.num_elem_segments <
          static_cast<uint32_t>(std::max(1, limits.max_elem_segments))) {
    std::vector<uint8_t> decl;
    decl.push_back(0x03);
    decl.push_back(kExternalFunction);
    EncodeU32Leb(1, &decl);
    EncodeU32Leb(func_idx, &decl);
    plan->appends.push_back(
        VectorSectionAppend{wasm::kSectionElement, 1, std::move(decl)});
  }

  if (analysis.export_names.size() <
      static_cast<size_t>(std::max(1, limits.max_exports))) {
    std::vector<uint8_t> exp_entry;
    EncodeExportEntry(UniqueExportName(analysis, export_tag, func_idx),
                      kExternalFunction, func_idx, &exp_entry);
    plan->appends.push_back(
        VectorSectionAppend{wasm::kSectionExport, 1, std::move(exp_entry)});
  }
}

void AppendFuncType(std::span<const ValueType> params,
                    std::span<const ValueType> results, ModuleEditPlan* plan) {
  std::vector<uint8_t> entry;
  if (!EncodeFuncTypeBody(params, results, &entry)) {
    return;
  }
  plan->appends.push_back(
      VectorSectionAppend{wasm::kSectionType, 1, std::move(entry)});
}

void AppendNameSubsection(uint8_t sub_id, std::span<const uint8_t> body,
                          std::vector<uint8_t>* out) {
  out->push_back(sub_id);
  EncodeU32Leb(static_cast<uint32_t>(body.size()), out);
  out->insert(out->end(), body.begin(), body.end());
}

bool BuildBranchHintCustomSection(const ModuleAnalysis& analysis,
                                  const GapEditLimits& limits, Random& rng,
                                  ModuleEditPlan* plan, std::string* detail) {
  struct FuncHints {
    uint32_t func_idx = 0;
    std::vector<std::pair<uint32_t, uint8_t>> hints;
  };
  std::vector<FuncHints> collected;
  for (const FunctionAnalysis& fn : analysis.functions) {
    std::vector<std::pair<uint32_t, uint8_t>> entries;
    for (const wasm::InstructionRecord& inst : fn.instructions) {
      if ((inst.opcode == kOpIf || inst.opcode == kOpBrIf) &&
          inst.offset >= fn.body_offset) {
        const uint32_t rel = inst.offset - fn.body_offset;
        if (entries.empty() || entries.back().first < rel) {
          entries.emplace_back(rel, rng.Coin() ? 1 : 0);
        }
      }
      if (entries.size() >= 8) {
        break;
      }
    }
    if (!entries.empty()) {
      collected.push_back(FuncHints{fn.index, std::move(entries)});
    }
    if (collected.size() >= 8) {
      break;
    }
  }

  // Add one small `if` helper when existing functions have no branches.
  if (collected.empty()) {
    const uint32_t max_types =
        static_cast<uint32_t>(std::max(1, limits.max_types));
    const uint32_t max_funcs =
        static_cast<uint32_t>(std::max(1, limits.max_defined_functions));
    if (analysis.num_types >= max_types ||
        analysis.num_defined_functions >= max_funcs) {
      return false;
    }
    const uint32_t sig_idx = analysis.num_types;
    const uint32_t func_idx = analysis.num_functions;
    const ValueType i32 = ValueType::I32();
    AppendFuncType({&i32, 1}, {&i32, 1}, plan);

    std::vector<uint8_t> code;
    AppendOp(kOpLocalGet, &code);
    EncodeU32Leb(0, &code);
    // `local.get 0` takes 2 bytes after the 1-byte `0x00` locals header, so
    // `kOpIf` sits at byte offset 3 from `body_offset`.
    const uint32_t if_rel_offset = 3;
    AppendOp(kOpIf, &code);
    code.push_back(kI32Code);
    AppendI32Const(7, &code);
    AppendOp(kOpElse, &code);
    AppendI32Const(9, &code);
    AppendEnd(&code);
    AppendEnd(&code);
    AppendExportedFunc(analysis, limits, sig_idx, {}, code, "bh_", func_idx,
                       plan);
    collected.push_back(
        FuncHints{func_idx, {{if_rel_offset, rng.Coin() ? 1 : 0}}});
  }

  std::vector<uint8_t> payload;
  EncodeU32Leb(static_cast<uint32_t>(collected.size()), &payload);
  for (const FuncHints& fh : collected) {
    EncodeU32Leb(fh.func_idx, &payload);
    EncodeU32Leb(static_cast<uint32_t>(fh.hints.size()), &payload);
    for (const auto& [br_off, dir] : fh.hints) {
      EncodeU32Leb(br_off, &payload);
      EncodeU32Leb(1, &payload);
      payload.push_back(dir);
    }
  }
  plan->custom_sections.push_back(CustomSectionInsert{
      "metadata.code.branch_hint", std::move(payload), /*before_code=*/true});
  *detail =
      StringPrintf("add-custom branch_hints (%zu funcs)", collected.size());
  return true;
}

bool BuildNameCustomSection(const ModuleAnalysis& analysis,
                            ModuleEditPlan* plan, std::string* detail) {
  std::vector<uint8_t> payload;

  std::vector<uint8_t> mod_name;
  EncodeUtf8Name("m_redline", &mod_name);
  AppendNameSubsection(0, mod_name, &payload);

  const uint32_t fn_count = std::min<uint32_t>(analysis.num_functions, 32);
  if (fn_count > 0) {
    std::vector<uint8_t> fn_map;
    EncodeU32Leb(fn_count, &fn_map);
    for (uint32_t i = 0; i < fn_count; ++i) {
      EncodeU32Leb(i, &fn_map);
      EncodeUtf8Name(StringPrintf("fn_%u", i), &fn_map);
    }
    AppendNameSubsection(1, fn_map, &payload);
  }

  const uint32_t type_count = std::min<uint32_t>(analysis.num_types, 16);
  if (type_count > 0) {
    std::vector<uint8_t> type_map;
    EncodeU32Leb(type_count, &type_map);
    for (uint32_t i = 0; i < type_count; ++i) {
      EncodeU32Leb(i, &type_map);
      EncodeUtf8Name(StringPrintf("ty_%u", i), &type_map);
    }
    AppendNameSubsection(4, type_map, &payload);
  }

  plan->custom_sections.push_back(
      CustomSectionInsert{"name", std::move(payload), /*before_code=*/false});
  *detail =
      StringPrintf("add-custom name (%u fns, %u types)", fn_count, type_count);
  return true;
}

}  // namespace

bool BuildCustomSectionGapEdit(const ModuleAnalysis& analysis,
                               const GapEditLimits& limits, Random& rng,
                               ModuleEditPlan* plan, std::string* detail) {
  const bool need_bh =
      !HasCustomSectionNamed(analysis, "metadata.code.branch_hint");
  const bool need_name = !HasCustomSectionNamed(analysis, "name");

  enum class CustomKind : uint8_t {
    kBranchHints,
    kName,
    kDebugSections,
  };
  std::vector<CustomKind> choices;
  if (need_bh) {
    choices.push_back(CustomKind::kBranchHints);
    choices.push_back(CustomKind::kBranchHints);
  }
  if (need_name) {
    choices.push_back(CustomKind::kName);
  }
  choices.push_back(CustomKind::kDebugSections);

  switch (rng.Pick(choices)) {
    case CustomKind::kBranchHints:
      return BuildBranchHintCustomSection(analysis, limits, rng, plan, detail);
    case CustomKind::kName:
      return BuildNameCustomSection(analysis, plan, detail);
    case CustomKind::kDebugSections: {
      std::vector<uint8_t> url_payload;
      EncodeUtf8Name("http://redline.local/mod.map", &url_payload);
      plan->custom_sections.push_back(CustomSectionInsert{
          "sourceMappingURL", std::move(url_payload), false});

      std::vector<uint8_t> dwarf_payload;
      EncodeUtf8Name("redline.dwo", &dwarf_payload);
      plan->custom_sections.push_back(CustomSectionInsert{
          "external_debug_info", std::move(dwarf_payload), false});

      std::vector<uint8_t> build_payload;
      EncodeUtf8Name("\x01\x02\x03\x04", &build_payload);
      plan->custom_sections.push_back(
          CustomSectionInsert{"build_id", std::move(build_payload), false});

      plan->custom_sections.push_back(
          CustomSectionInsert{".debug_info", {0x01, 0x02}, false});
      *detail = "add-custom debug sections";
      return true;
    }
  }
  return false;
}

bool BuildStringRefGapEdit(const ModuleAnalysis& analysis,
                           const GapEditLimits& limits, Random& rng,
                           ModuleEditPlan* plan, std::string* detail) {
  const uint32_t max_types =
      static_cast<uint32_t>(std::max(1, limits.max_types));
  const uint32_t max_globals =
      static_cast<uint32_t>(std::max(1, limits.max_globals));
  const uint32_t max_funcs =
      static_cast<uint32_t>(std::max(1, limits.max_defined_functions));

  // Keep literal #0 empty so zero-length array/memory encodes never trap.
  const uint32_t lit_base = analysis.num_stringref_literals;
  plan->stringref_appends = {"", "wasm", "a\xc3\xa9z", "12.5"};
  const uint32_t non_empty_lit = lit_base + 1;

  bool added_global = false;
  if (analysis.num_globals < max_globals && rng.Coin()) {
    std::vector<uint8_t> ge;
    const ValueType str_t =
        ValueType::AbstractRef(ValueTypeKind::kStringRef, false);
    if (EncodeValueType(str_t, &ge)) {
      ge.push_back(0x00);
      AppendOp(kOpStringConst, &ge);
      EncodeU32Leb(non_empty_lit, &ge);
      AppendEnd(&ge);
      plan->appends.push_back(
          VectorSectionAppend{wasm::kSectionGlobal, 1, std::move(ge)});
      added_global = true;
    }
  }

  bool added_func = false;
  if (analysis.num_types + 3 <= max_types &&
      analysis.num_defined_functions < max_funcs) {
    uint32_t next_ti = analysis.num_types;
    uint32_t i8_arr_ti = TypeDefInfo::kNoTypeIndex;
    uint32_t i16_arr_ti = TypeDefInfo::kNoTypeIndex;
    for (uint32_t ti = 0; ti < analysis.types.size(); ++ti) {
      const TypeDefInfo& td = analysis.types[ti];
      if (td.kind == TypeDefKind::kArray && !td.is_shared && td.element_mut) {
        if (td.element_type.kind == ValueTypeKind::kI8 &&
            i8_arr_ti == TypeDefInfo::kNoTypeIndex) {
          i8_arr_ti = ti;
        } else if (td.element_type.kind == ValueTypeKind::kI16 &&
                   i16_arr_ti == TypeDefInfo::kNoTypeIndex) {
          i16_arr_ti = ti;
        }
      }
    }
    auto add_packed_array = [&](ValueTypeKind kind) -> uint32_t {
      std::vector<uint8_t> entry;
      entry.push_back(kTypeCodeArray);
      if (!EncodeStorageType(ValueType{kind}, &entry)) {
        return TypeDefInfo::kNoTypeIndex;
      }
      entry.push_back(0x01);
      plan->appends.push_back(
          VectorSectionAppend{wasm::kSectionType, 1, std::move(entry)});
      return next_ti++;
    };
    if (i8_arr_ti == TypeDefInfo::kNoTypeIndex) {
      i8_arr_ti = add_packed_array(ValueTypeKind::kI8);
    }
    if (i16_arr_ti == TypeDefInfo::kNoTypeIndex) {
      i16_arr_ti = add_packed_array(ValueTypeKind::kI16);
    }

    const uint32_t sig_ti = next_ti++;
    const ValueType i32 = ValueType::I32();
    AppendFuncType({}, {&i32, 1}, plan);

    std::optional<uint32_t> safe_mem;
    for (uint32_t mi = 0; mi < analysis.memories.size(); ++mi) {
      const wasm::MemoryInfo& m = analysis.memories[mi];
      if (!m.is_shared && !m.is_memory64 && m.initial_pages > 0) {
        safe_mem = mi;
        break;
      }
    }

    std::vector<uint8_t> code;
    auto push_zero_len_str = [&](uint32_t lit_idx) {
      AppendOp(kOpStringConst, &code);
      EncodeU32Leb(lit_idx, &code);
    };

    for (const SynthStringRefOpcode& op : wasm::AllSynthStringRefOpcodes()) {
      if (op.imm == StringRefImmKind::kMemory && !safe_mem.has_value()) {
        continue;
      }
      if (op.array_kind == StringRefArrayKind::kI8 &&
          i8_arr_ti == TypeDefInfo::kNoTypeIndex) {
        continue;
      }
      if (op.array_kind == StringRefArrayKind::kI16 &&
          i16_arr_ti == TypeDefInfo::kNoTypeIndex) {
        continue;
      }

      const uint32_t lit_for_op =
          (op.imm == StringRefImmKind::kMemory &&
           op.mem_addr_param_index == 1) ||
                  (op.array_kind != StringRefArrayKind::kNone && op.array_write)
              ? lit_base
              : non_empty_lit;

      for (size_t pi = 0; pi < op.params.size(); ++pi) {
        if (static_cast<int>(pi) == op.mem_addr_param_index) {
          AppendI32Const(0, &code);
          continue;
        }
        if (static_cast<int>(pi) == op.array_param_index) {
          const uint32_t arr_ti =
              op.array_kind == StringRefArrayKind::kI8 ? i8_arr_ti : i16_arr_ti;
          AppendI32Const(4, &code);
          AppendOp(kOpArrayNewDefault, &code);
          EncodeU32Leb(arr_ti, &code);
          continue;
        }
        const ValueType& pt = op.params[pi];
        if (pt.kind == ValueTypeKind::kStringRef) {
          push_zero_len_str(lit_for_op);
        } else if (pt.kind == ValueTypeKind::kStringViewWtf8) {
          push_zero_len_str(non_empty_lit);
          AppendOp(kOpStringAsWtf8, &code);
        } else if (pt.kind == ValueTypeKind::kStringViewWtf16) {
          push_zero_len_str(non_empty_lit);
          AppendOp(kOpStringAsWtf16, &code);
        } else if (pt.kind == ValueTypeKind::kStringViewIter) {
          push_zero_len_str(non_empty_lit);
          AppendOp(kOpStringAsIter, &code);
        } else if (op.opcode == static_cast<uint32_t>(kOpStringFromCodePoint)) {
          AppendI32Const('A', &code);
        } else {
          // Keep slice start and length 0 so bounded ops never trap.
          AppendI32Const(0, &code);
        }
      }

      AppendOp(op.opcode, &code);
      if (op.imm == StringRefImmKind::kMemory) {
        EncodeU32Leb(*safe_mem, &code);
      } else if (op.imm == StringRefImmKind::kStringConst) {
        EncodeU32Leb(non_empty_lit, &code);
      }
      for (size_t ri = 0; ri < op.results.size(); ++ri) {
        AppendOp(kOpDrop, &code);
      }
    }

    AppendI32Const(1, &code);
    AppendEnd(&code);
    AppendExportedFunc(analysis, limits, sig_ti, {}, code, "str_",
                       analysis.num_functions, plan);
    added_func = true;
  }

  *detail = StringPrintf("add-stringref (g=%d fn=%d)", added_global ? 1 : 0,
                         added_func ? 1 : 0);
  return true;
}

namespace {

bool BuildVarianceSubtypeGap(const ModuleAnalysis& analysis,
                             const GapEditLimits& limits, Random& rng,
                             ModuleEditPlan* plan, std::string* detail) {
  const uint32_t max_types =
      static_cast<uint32_t>(std::max(1, limits.max_types));
  const uint32_t max_funcs =
      static_cast<uint32_t>(std::max(1, limits.max_defined_functions));
  if (analysis.num_types + 5 > max_types) {
    return false;
  }

  const uint32_t fn_parent_ti = analysis.num_types;
  const uint32_t fn_child_ti = fn_parent_ti + 1;
  const uint32_t st_parent_ti = fn_parent_ti + 2;
  const uint32_t st_child_ti = fn_parent_ti + 3;
  const uint32_t export_sig_ti = fn_parent_ti + 4;

  const ValueType i32 = ValueType::I32();
  const ValueType eq_null = ValueType::AbstractRef(ValueTypeKind::kEqRef, true);
  const ValueType any_null =
      ValueType::AbstractRef(ValueTypeKind::kAnyRef, true);
  const ValueType i31_nn =
      ValueType::AbstractRef(ValueTypeKind::kI31Ref, false);

  // `fn_parent`: (eqref, i32) -> anyref.
  {
    std::vector<uint8_t> entry;
    entry.push_back(wasm::kTypeCodeSub);
    EncodeU32Leb(0, &entry);
    const ValueType params[] = {eq_null, i32};
    if (!EncodeFuncTypeBody(params, {&any_null, 1}, &entry)) {
      return false;
    }
    plan->appends.push_back(
        VectorSectionAppend{wasm::kSectionType, 1, std::move(entry)});
  }
  // `fn_child` <: `fn_parent`: contravariant `anyref` param, covariant `i31`.
  {
    std::vector<uint8_t> entry;
    entry.push_back(wasm::kTypeCodeSubFinal);
    EncodeU32Leb(1, &entry);
    EncodeU32Leb(fn_parent_ti, &entry);
    const ValueType params[] = {any_null, i32};
    if (!EncodeFuncTypeBody(params, {&i31_nn, 1}, &entry)) {
      return false;
    }
    plan->appends.push_back(
        VectorSectionAppend{wasm::kSectionType, 1, std::move(entry)});
  }
  // `st_parent`: struct {(mut eqref), eqref}.
  {
    std::vector<uint8_t> entry;
    entry.push_back(wasm::kTypeCodeSub);
    EncodeU32Leb(0, &entry);
    const StructFieldInfo fields[] = {{eq_null, true}, {eq_null, false}};
    if (!EncodeStructTypeBody(fields, &entry)) {
      return false;
    }
    plan->appends.push_back(
        VectorSectionAppend{wasm::kSectionType, 1, std::move(entry)});
  }
  // `st_child` <: `st_parent`: invariant mut field, covariant immut field.
  {
    std::vector<uint8_t> entry;
    entry.push_back(wasm::kTypeCodeSubFinal);
    EncodeU32Leb(1, &entry);
    EncodeU32Leb(st_parent_ti, &entry);
    const StructFieldInfo fields[] = {
        {eq_null, true}, {i31_nn, false}, {i32, false}};
    if (!EncodeStructTypeBody(fields, &entry)) {
      return false;
    }
    plan->appends.push_back(
        VectorSectionAppend{wasm::kSectionType, 1, std::move(entry)});
  }

  if (analysis.num_defined_functions + 2 <= max_funcs) {
    AppendFuncType({}, {&i32, 1}, plan);
    const uint32_t child_fn_idx = analysis.num_functions;
    const uint32_t caller_fn_idx = child_fn_idx + 1;

    // `child_fn`: returns `(ref i31)` from param 1.
    std::vector<uint8_t> child_code;
    AppendOp(kOpLocalGet, &child_code);
    EncodeU32Leb(1, &child_code);
    AppendOp(kOpRefI31, &child_code);
    AppendEnd(&child_code);
    AppendExportedFunc(analysis, limits, fn_child_ti, {}, child_code, "subf_",
                       child_fn_idx, plan, /*add_decl_elem=*/true);

    // `caller_fn`: invokes `child_fn` via `call_ref fn_parent_ti` and allocates
    // `st_child_ti`.
    std::vector<uint8_t> caller_code;
    AppendI32Const(9, &caller_code);
    AppendOp(kOpRefI31, &caller_code);
    AppendI32Const(3, &caller_code);
    AppendOp(kOpRefFunc, &caller_code);
    EncodeU32Leb(child_fn_idx, &caller_code);
    AppendOp(kOpCallRef, &caller_code);
    EncodeU32Leb(fn_parent_ti, &caller_code);
    AppendOp(kOpDrop, &caller_code);

    AppendI32Const(1, &caller_code);
    AppendOp(kOpRefI31, &caller_code);
    AppendI32Const(2, &caller_code);
    AppendOp(kOpRefI31, &caller_code);
    AppendI32Const(static_cast<int32_t>(rng.Range(1, 20)), &caller_code);
    AppendOp(kOpStructNew, &caller_code);
    EncodeU32Leb(st_child_ti, &caller_code);
    AppendOp(kOpDrop, &caller_code);
    AppendI32Const(1, &caller_code);
    AppendEnd(&caller_code);
    AppendExportedFunc(analysis, limits, export_sig_ti, {}, caller_code,
                       "subc_", caller_fn_idx, plan);
  }
  *detail = "add-subtype-variance";
  return true;
}

bool BuildLegacyEhRethrowDelegateGap(const ModuleAnalysis& analysis,
                                     const GapEditLimits& limits,
                                     ModuleEditPlan* plan,
                                     std::string* detail) {
  if (analysis.has_exnref) {
    return false;
  }
  const uint32_t max_types =
      static_cast<uint32_t>(std::max(1, limits.max_types));
  const uint32_t max_funcs =
      static_cast<uint32_t>(std::max(1, limits.max_defined_functions));
  const uint32_t max_tags = static_cast<uint32_t>(std::max(1, limits.max_tags));
  if (analysis.num_types + 2 > max_types ||
      analysis.num_defined_functions >= max_funcs) {
    return false;
  }

  uint32_t void_tag_idx = UINT32_MAX;
  for (uint32_t ti = 0; ti < analysis.tags.size(); ++ti) {
    if (analysis.tags[ti].params.empty() && analysis.tags[ti].results.empty()) {
      void_tag_idx = ti;
      break;
    }
  }
  uint32_t next_type = analysis.num_types;
  if (void_tag_idx == UINT32_MAX) {
    if (analysis.num_tags >= max_tags) {
      return false;
    }
    const uint32_t tag_sig = next_type++;
    AppendFuncType({}, {}, plan);
    std::vector<uint8_t> tag_entry;
    tag_entry.push_back(0x00);
    EncodeU32Leb(tag_sig, &tag_entry);
    plan->appends.push_back(
        VectorSectionAppend{wasm::kSectionTag, 1, std::move(tag_entry)});
    void_tag_idx = analysis.num_tags;
  }

  const uint32_t fn_sig = next_type++;
  const ValueType i32 = ValueType::I32();
  AppendFuncType({&i32, 1}, {&i32, 1}, plan);

  // Outer `try (result i32)` catches both the nested `delegate 1` and
  // `catch -> if -> rethrow 1` inside `catch_all`.
  std::vector<uint8_t> code;
  AppendOp(kOpTry, &code);
  code.push_back(kI32Code);

  AppendOp(kOpTry, &code);
  code.push_back(kVoidBlockType);
  AppendOp(kOpTry, &code);
  code.push_back(kVoidBlockType);
  AppendOp(kOpLocalGet, &code);
  EncodeU32Leb(0, &code);
  AppendOp(kOpIf, &code);
  code.push_back(kVoidBlockType);
  AppendOp(kOpThrow, &code);
  EncodeU32Leb(void_tag_idx, &code);
  AppendEnd(&code);
  AppendOp(kOpDelegate, &code);
  EncodeU32Leb(1, &code);
  AppendEnd(&code);

  AppendOp(kOpTry, &code);
  code.push_back(kVoidBlockType);
  AppendOp(kOpThrow, &code);
  EncodeU32Leb(void_tag_idx, &code);
  AppendOp(kOpCatch, &code);
  EncodeU32Leb(void_tag_idx, &code);
  AppendOp(kOpLocalGet, &code);
  EncodeU32Leb(0, &code);
  AppendOp(kOpI32Const, &code);
  EncodeI32Leb(0, &code);
  AppendOp(wasm::kOpI32Eq, &code);
  AppendOp(kOpIf, &code);
  code.push_back(kVoidBlockType);
  AppendOp(kOpRethrow, &code);
  EncodeU32Leb(1, &code);
  AppendEnd(&code);
  AppendEnd(&code);

  AppendI32Const(1, &code);
  AppendOp(kOpCatchAll, &code);
  AppendI32Const(2, &code);
  AppendEnd(&code);
  AppendEnd(&code);

  AppendExportedFunc(analysis, limits, fn_sig, {}, code, "eh_",
                     analysis.num_functions, plan);
  *detail = "add-legacy-eh-rethrow-delegate";
  return true;
}

bool BuildConstExprGcAndSegGap(const ModuleAnalysis& analysis,
                               const GapEditLimits& limits, Random& rng,
                               std::span<const double> numbers,
                               ModuleEditPlan* plan, std::string* detail) {
  const uint32_t max_types =
      static_cast<uint32_t>(std::max(1, limits.max_types));
  const uint32_t max_globals =
      static_cast<uint32_t>(std::max(1, limits.max_globals));
  const uint32_t max_data =
      static_cast<uint32_t>(std::max(1, limits.max_data_segments));
  const uint32_t max_elems =
      static_cast<uint32_t>(std::max(1, limits.max_elem_segments));
  if (analysis.num_types + 5 > max_types ||
      analysis.num_globals + 2 > max_globals ||
      analysis.num_data_segments >= max_data ||
      analysis.num_elem_segments + 2 > max_elems ||
      analysis.num_defined_functions >=
          static_cast<uint32_t>(std::max(1, limits.max_defined_functions))) {
    return false;
  }

  const uint32_t main_ti = analysis.num_types;
  const uint32_t desc_ti = main_ti + 1;
  const uint32_t arr_i8_ti = main_ti + 2;
  const uint32_t arr_func_ti = main_ti + 3;
  const uint32_t fn_sig_ti = main_ti + 4;

  // `rec { 0: descriptor 1 struct { i32 }, 1: describes 0 struct {} }`.
  {
    std::vector<uint8_t> rec;
    rec.push_back(kTypeCodeRec);
    EncodeU32Leb(2, &rec);
    rec.push_back(kTypeCodeDescriptor);
    EncodeU32Leb(desc_ti, &rec);
    rec.push_back(kTypeCodeStruct);
    EncodeU32Leb(1, &rec);
    rec.push_back(kI32Code);
    rec.push_back(0x01);
    rec.push_back(kTypeCodeDescribes);
    EncodeU32Leb(main_ti, &rec);
    rec.push_back(kTypeCodeStruct);
    EncodeU32Leb(0, &rec);
    plan->appends.push_back(
        VectorSectionAppend{wasm::kSectionType, 1, std::move(rec)});
  }
  {
    std::vector<uint8_t> arr;
    arr.push_back(kTypeCodeArray);
    if (!EncodeStorageType(ValueType{ValueTypeKind::kI8}, &arr)) {
      return false;
    }
    arr.push_back(0x01);
    plan->appends.push_back(
        VectorSectionAppend{wasm::kSectionType, 1, std::move(arr)});
  }
  {
    std::vector<uint8_t> arr;
    arr.push_back(kTypeCodeArray);
    if (!EncodeStorageType(
            ValueType::AbstractRef(ValueTypeKind::kFuncRef, true), &arr)) {
      return false;
    }
    arr.push_back(0x01);
    plan->appends.push_back(
        VectorSectionAppend{wasm::kSectionType, 1, std::move(arr)});
  }
  const ValueType i32 = ValueType::I32();
  AppendFuncType({}, {&i32, 1}, plan);

  // Add one passive data segment + one passive funcref segment.
  plan->ensure_data_count = true;
  const uint32_t data_idx = analysis.num_data_segments;
  {
    std::vector<uint8_t> seg = {0x01, 0x04, 0x11, 0x22, 0x33, 0x44};
    plan->appends.push_back(
        VectorSectionAppend{wasm::kSectionData, 1, std::move(seg)});
  }

  const uint32_t fn_idx = analysis.num_functions;
  const uint32_t elem_idx = analysis.num_elem_segments;
  {
    std::vector<uint8_t> seg;
    seg.push_back(0x05);  // passive segment with init exprs
    if (!EncodeValueType(ValueType::AbstractRef(ValueTypeKind::kFuncRef, true),
                         &seg)) {
      return false;
    }
    EncodeU32Leb(1, &seg);
    AppendOp(kOpRefFunc, &seg);
    EncodeU32Leb(fn_idx, &seg);
    AppendEnd(&seg);
    plan->appends.push_back(
        VectorSectionAppend{wasm::kSectionElement, 1, std::move(seg)});
  }

  auto append_global = [&](ValueType gt, std::span<const uint8_t> expr) {
    std::vector<uint8_t> g;
    if (!EncodeValueType(gt, &g)) {
      return;
    }
    g.push_back(0x00);
    g.insert(g.end(), expr.begin(), expr.end());
    AppendEnd(&g);
    plan->appends.push_back(
        VectorSectionAppend{wasm::kSectionGlobal, 1, std::move(g)});
  };

  // Global 0: `struct.new_desc` with `struct.new_default desc_ti`.
  {
    std::vector<uint8_t> ex;
    AppendI32Const(wasm::PickInterestingI32(rng, numbers), &ex);
    AppendOp(kOpStructNewDefault, &ex);
    EncodeU32Leb(desc_ti, &ex);
    AppendOp(kOpStructNewDesc, &ex);
    EncodeU32Leb(main_ti, &ex);
    append_global(ValueType::IndexedRef(main_ti, false), ex);
  }
  // Global 1: `extern.convert_any` + `any.convert_extern`.
  {
    std::vector<uint8_t> ex;
    AppendI32Const(7, &ex);
    AppendOp(kOpRefI31, &ex);
    AppendOp(kOpExternConvertAny, &ex);
    AppendOp(kOpAnyConvertExtern, &ex);
    append_global(ValueType::AbstractRef(ValueTypeKind::kAnyRef, true), ex);
  }

  // Add an exported helper using `fn_idx` and `arr_i8_ti`/`main_ti` so Liftoff
  // and Turboshaft decode `ref.get_desc`, `ref.cast_desc_eq`,
  // `array.new_data/elem`, `array.init_data/elem`, `br_on_cast`, and
  // `i64.*128` at runtime.
  std::vector<uint8_t> code;
  // `array.new_data` and `array.new_elem` in body code (both non-const).
  AppendI32Const(0, &code);
  AppendI32Const(2, &code);
  AppendOp(kOpArrayNewData, &code);
  EncodeU32Leb(arr_i8_ti, &code);
  EncodeU32Leb(data_idx, &code);
  AppendOp(kOpDrop, &code);

  AppendI32Const(0, &code);
  AppendI32Const(1, &code);
  AppendOp(kOpArrayNewElem, &code);
  EncodeU32Leb(arr_func_ti, &code);
  EncodeU32Leb(elem_idx, &code);
  AppendOp(kOpDrop, &code);
  // `i64.add128`, `i64.sub128`, `i64.mul_wide_s`, `i64.mul_wide_u`.
  for (uint32_t wide_op :
       {kOpI64Add128, kOpI64Sub128, kOpI64MulWideS, kOpI64MulWideU}) {
    const int arity =
        (wide_op == kOpI64Add128 || wide_op == kOpI64Sub128) ? 4 : 2;
    for (int a = 0; a < arity; ++a) {
      AppendI64Const(a + 1, &code);
    }
    AppendOp(wide_op, &code);
    AppendOp(kOpDrop, &code);
    AppendOp(kOpDrop, &code);
  }

  // `ref.test` nonnull->nonnull folding + `i31.get_s` / `i31.get_u`.
  AppendI32Const(5, &code);
  AppendOp(kOpRefI31, &code);
  std::vector<uint8_t> i31_ht;
  EncodeHeapType(ValueType::AbstractRef(ValueTypeKind::kI31Ref, false),
                 &i31_ht);
  AppendOp(kOpRefTest, &code);
  code.insert(code.end(), i31_ht.begin(), i31_ht.end());
  AppendOp(kOpDrop, &code);

  // `br_on_cast` on abstract types into an `i31ref` block result.
  AppendOp(kOpBlock, &code);
  std::vector<uint8_t> i31_bt;
  if (!wasm::EncodeBlockType(
          ValueType::AbstractRef(ValueTypeKind::kI31Ref, true), &i31_bt)) {
    return false;
  }
  code.insert(code.end(), i31_bt.begin(), i31_bt.end());
  AppendI32Const(11, &code);
  AppendOp(kOpRefI31, &code);
  wasm::BrOnCastInstruction br1{
      kOpBrOnCast, 0, ValueType::AbstractRef(ValueTypeKind::kEqRef, false),
      ValueType::AbstractRef(ValueTypeKind::kI31Ref, false)};
  std::vector<uint8_t> br1_bytes;
  if (wasm::EncodeBrOnCastInstruction(br1, &br1_bytes)) {
    code.insert(code.end(), br1_bytes.begin(), br1_bytes.end());
  }
  AppendOp(kOpDrop, &code);
  AppendI32Const(12, &code);
  AppendOp(kOpRefI31, &code);
  AppendEnd(&code);
  AppendOp(kOpI31GetS, &code);
  AppendOp(kOpDrop, &code);

  // Descriptor alloc + `ref.get_desc` + `ref.cast_desc_eq` +
  // `struct.new_default_desc`.
  AppendOp(kOpStructNewDefault, &code);
  EncodeU32Leb(desc_ti, &code);
  AppendOp(kOpStructNewDefaultDesc, &code);
  EncodeU32Leb(main_ti, &code);
  AppendOp(kOpLocalTee, &code);
  EncodeU32Leb(0, &code);
  AppendOp(kOpLocalGet, &code);
  EncodeU32Leb(0, &code);
  AppendOp(kOpRefGetDesc, &code);
  EncodeU32Leb(main_ti, &code);
  std::vector<uint8_t> main_ht;
  EncodeHeapType(ValueType::IndexedRef(main_ti, /*nullable=*/false), &main_ht);
  AppendOp(kOpRefCastDescEq, &code);
  code.insert(code.end(), main_ht.begin(), main_ht.end());
  AppendOp(kOpDrop, &code);

  // Zero-length `array.init_data` / `array.init_elem` / `array.fill` / `copy`.
  AppendI32Const(4, &code);
  AppendOp(kOpArrayNewDefault, &code);
  EncodeU32Leb(arr_i8_ti, &code);
  AppendOp(kOpLocalTee, &code);
  EncodeU32Leb(1, &code);
  AppendI32Const(0, &code);
  AppendI32Const(0, &code);
  AppendI32Const(0, &code);
  AppendOp(kOpArrayInitData, &code);
  EncodeU32Leb(arr_i8_ti, &code);
  EncodeU32Leb(data_idx, &code);

  AppendOp(kOpLocalGet, &code);
  EncodeU32Leb(1, &code);
  AppendI32Const(0, &code);
  AppendI32Const(0, &code);
  AppendOp(kOpArraySet, &code);
  EncodeU32Leb(arr_i8_ti, &code);
  AppendOp(kOpLocalGet, &code);
  EncodeU32Leb(1, &code);
  AppendOp(kOpArrayLen, &code);
  AppendOp(kOpDrop, &code);

  AppendI32Const(4, &code);
  AppendOp(kOpArrayNewDefault, &code);
  EncodeU32Leb(arr_func_ti, &code);
  AppendI32Const(0, &code);
  AppendI32Const(0, &code);
  AppendI32Const(0, &code);
  AppendOp(kOpArrayInitElem, &code);
  EncodeU32Leb(arr_func_ti, &code);
  EncodeU32Leb(elem_idx, &code);

  // Zero-length memory/table bulk ops when non-shared resources exist.
  for (uint32_t mi = 0; mi < analysis.memories.size(); ++mi) {
    const wasm::MemoryInfo& m = analysis.memories[mi];
    if (!m.is_shared && !m.is_memory64 && m.initial_pages > 0) {
      AppendI32Const(0, &code);
      AppendI32Const(0, &code);
      AppendI32Const(0, &code);
      AppendOp(kOpMemoryInit, &code);
      EncodeU32Leb(data_idx, &code);
      EncodeU32Leb(mi, &code);
      AppendI32Const(0, &code);
      AppendI32Const(0, &code);
      AppendI32Const(0, &code);
      AppendOp(kOpMemoryCopy, &code);
      EncodeU32Leb(mi, &code);
      EncodeU32Leb(mi, &code);
      AppendI32Const(0, &code);
      AppendI32Const(0, &code);
      AppendI32Const(0, &code);
      AppendOp(kOpMemoryFill, &code);
      EncodeU32Leb(mi, &code);
      break;
    }
  }
  for (uint32_t ti = 0; ti < analysis.tables.size(); ++ti) {
    const wasm::TableInfo& t = analysis.tables[ti];
    // Passive `elem_idx` has nullable `funcref`, so non-nullable `(ref func)`
    // tables cannot take `table.init` from it.
    if (!t.is_shared && !t.is_table64 &&
        t.element_type ==
            ValueType::AbstractRef(ValueTypeKind::kFuncRef, true)) {
      AppendI32Const(0, &code);
      AppendI32Const(0, &code);
      AppendI32Const(0, &code);
      AppendOp(kOpTableInit, &code);
      EncodeU32Leb(elem_idx, &code);
      EncodeU32Leb(ti, &code);
      AppendI32Const(0, &code);
      AppendI32Const(0, &code);
      AppendI32Const(0, &code);
      AppendOp(kOpTableCopy, &code);
      EncodeU32Leb(ti, &code);
      EncodeU32Leb(ti, &code);
      break;
    }
  }

  AppendI32Const(1, &code);
  AppendEnd(&code);

  const ValueType locals[] = {
      ValueType::IndexedRef(main_ti, true),
      ValueType::IndexedRef(arr_i8_ti, true),
  };
  AppendExportedFunc(analysis, limits, fn_sig_ti, locals, code, "gcnum_",
                     fn_idx, plan);
  *detail = "add-constexpr-gc-seg-numeric";
  return true;
}

}  // namespace

bool BuildSubtypeAndFeatureGapEdit(const ModuleAnalysis& analysis,
                                   const GapEditLimits& limits, Random& rng,
                                   std::span<const double> numbers,
                                   ModuleEditPlan* plan, std::string* detail) {
  enum class GapKind : uint8_t {
    kVarianceSubtype,
    kLegacyEh,
    kConstExprGcSeg,
  };
  std::vector<GapKind> choices = {GapKind::kVarianceSubtype,
                                  GapKind::kConstExprGcSeg};
  if (!analysis.has_exnref) {
    choices.push_back(GapKind::kLegacyEh);
  }
  const GapKind first = rng.Pick(choices);
  std::vector<GapKind> order = {first};
  for (GapKind k : choices) {
    if (k != first) {
      order.push_back(k);
    }
  }
  for (GapKind k : order) {
    ModuleEditPlan attempt;
    bool ok = false;
    switch (k) {
      case GapKind::kVarianceSubtype:
        ok = BuildVarianceSubtypeGap(analysis, limits, rng, &attempt, detail);
        break;
      case GapKind::kLegacyEh:
        ok =
            BuildLegacyEhRethrowDelegateGap(analysis, limits, &attempt, detail);
        break;
      case GapKind::kConstExprGcSeg:
        ok = BuildConstExprGcAndSegGap(analysis, limits, rng, numbers, &attempt,
                                       detail);
        break;
    }
    if (ok) {
      *plan = std::move(attempt);
      return true;
    }
  }
  return false;
}

}  // namespace wasm_module_edit
}  // namespace redline
