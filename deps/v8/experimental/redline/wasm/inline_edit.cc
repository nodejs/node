// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/wasm/inline_edit.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/wasm/module_edit.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/values.h"
#include "experimental/redline/wasm/wire_builder.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {
namespace wasm {

namespace {

void AppendLocalGet(uint32_t idx, std::vector<uint8_t>* out) {
  AppendOp(kOpLocalGet, out);
  EncodeU32Leb(idx, out);
}

void AppendLocalTee(uint32_t idx, std::vector<uint8_t>* out) {
  AppendOp(kOpLocalTee, out);
  EncodeU32Leb(idx, out);
}

void AppendCall(uint32_t func_idx, std::vector<uint8_t>* out) {
  AppendOp(kOpCall, out);
  EncodeU32Leb(func_idx, out);
}

bool CanPassZeroArgScalarOrExtern(const ValueType& vt) {
  return vt == ValueType::I32() || vt == ValueType::I64() ||
         vt == ValueType::F32() || vt == ValueType::F64() ||
         (vt.kind == ValueTypeKind::kExternRef && vt.nullable && !vt.shared);
}

// Tracks types appended within one `ModuleEditPlan` after `analysis.num_types`.
class PendingTypes {
 public:
  PendingTypes(const ModuleAnalysis& analysis, uint32_t max_types)
      : analysis_(analysis), max_types_(max_types) {}

  uint32_t FindOrAddFunc(std::span<const ValueType> params,
                         std::span<const ValueType> results, bool* ok) {
    for (uint32_t ti = 0; ti < analysis_.types.size(); ++ti) {
      const TypeDefInfo& td = analysis_.types[ti];
      if (td.kind != TypeDefKind::kFunction || td.is_shared ||
          td.has_descriptor || td.is_descriptor) {
        continue;
      }
      if (td.params.size() == params.size() &&
          td.results.size() == results.size() &&
          std::equal(td.params.begin(), td.params.end(), params.begin()) &&
          std::equal(td.results.begin(), td.results.end(), results.begin())) {
        *ok = true;
        return ti;
      }
    }
    for (const PendingFunc& pf : pending_funcs_) {
      if (pf.params.size() == params.size() &&
          pf.results.size() == results.size() &&
          std::equal(pf.params.begin(), pf.params.end(), params.begin()) &&
          std::equal(pf.results.begin(), pf.results.end(), results.begin())) {
        *ok = true;
        return pf.index;
      }
    }
    if (TotalTypes() >= max_types_) {
      *ok = false;
      return TypeDefInfo::kNoTypeIndex;
    }
    std::vector<uint8_t> entry;
    if (!EncodeFuncTypeBody(params, results, &entry)) {
      *ok = false;
      return TypeDefInfo::kNoTypeIndex;
    }
    const uint32_t idx = TotalTypes();
    pending_entries_.push_back(std::move(entry));
    pending_funcs_.push_back(
        PendingFunc{idx, std::vector<ValueType>(params.begin(), params.end()),
                    std::vector<ValueType>(results.begin(), results.end())});
    *ok = true;
    return idx;
  }

  uint32_t FindOrAddSuiteStruct(bool* ok) {
    if (suite_struct_ != TypeDefInfo::kNoTypeIndex) {
      *ok = true;
      return suite_struct_;
    }
    const std::array<StructFieldInfo, 3> target = {{
        {ValueType::I32(), true},
        {ValueType::F64(), true},
        {ValueType::AbstractRef(ValueTypeKind::kEqRef, true), true},
    }};
    for (uint32_t ti = 0; ti < analysis_.types.size(); ++ti) {
      const TypeDefInfo& td = analysis_.types[ti];
      if (td.kind == TypeDefKind::kStruct && !td.is_shared &&
          !td.has_descriptor && !td.is_descriptor && td.fields.size() == 3 &&
          td.fields[0].mut && td.fields[0].type == target[0].type &&
          td.fields[1].mut && td.fields[1].type == target[1].type &&
          td.fields[2].mut && td.fields[2].type == target[2].type) {
        suite_struct_ = ti;
        *ok = true;
        return ti;
      }
    }
    if (TotalTypes() >= max_types_) {
      *ok = false;
      return TypeDefInfo::kNoTypeIndex;
    }
    std::vector<uint8_t> entry;
    if (!EncodeStructTypeBody(target, &entry)) {
      *ok = false;
      return TypeDefInfo::kNoTypeIndex;
    }
    suite_struct_ = TotalTypes();
    pending_entries_.push_back(std::move(entry));
    *ok = true;
    return suite_struct_;
  }

  uint32_t FindOrAddSuiteArray(bool* ok) {
    if (suite_array_ != TypeDefInfo::kNoTypeIndex) {
      *ok = true;
      return suite_array_;
    }
    for (uint32_t ti = 0; ti < analysis_.types.size(); ++ti) {
      const TypeDefInfo& td = analysis_.types[ti];
      if (td.kind == TypeDefKind::kArray && !td.is_shared &&
          !td.has_descriptor && !td.is_descriptor && td.element_mut &&
          td.element_type == ValueType::I32()) {
        suite_array_ = ti;
        *ok = true;
        return ti;
      }
    }
    if (TotalTypes() >= max_types_) {
      *ok = false;
      return TypeDefInfo::kNoTypeIndex;
    }
    std::vector<uint8_t> entry;
    entry.push_back(kTypeCodeArray);
    if (!EncodeStorageType(ValueType::I32(), &entry)) {
      *ok = false;
      return TypeDefInfo::kNoTypeIndex;
    }
    entry.push_back(0x01);
    suite_array_ = TotalTypes();
    pending_entries_.push_back(std::move(entry));
    *ok = true;
    return suite_array_;
  }

  void Flush(ModuleEditPlan* plan) {
    if (pending_entries_.empty()) {
      return;
    }
    std::vector<uint8_t> packed;
    for (const std::vector<uint8_t>& e : pending_entries_) {
      packed.insert(packed.end(), e.begin(), e.end());
    }
    plan->appends.push_back(VectorSectionAppend{
        kSectionType, static_cast<uint32_t>(pending_entries_.size()),
        std::move(packed)});
    pending_entries_.clear();
  }

 private:
  struct PendingFunc {
    uint32_t index = 0;
    std::vector<ValueType> params;
    std::vector<ValueType> results;
  };

  uint32_t TotalTypes() const {
    return analysis_.num_types + static_cast<uint32_t>(pending_entries_.size());
  }

  const ModuleAnalysis& analysis_;
  uint32_t max_types_ = 0;
  std::vector<std::vector<uint8_t>> pending_entries_;
  std::vector<PendingFunc> pending_funcs_;
  uint32_t suite_struct_ = TypeDefInfo::kNoTypeIndex;
  uint32_t suite_array_ = TypeDefInfo::kNoTypeIndex;
};

struct NameAllocator {
  explicit NameAllocator(const ModuleAnalysis& analysis)
      : used(analysis.export_names.begin(), analysis.export_names.end()) {}

  std::string Next(const char* prefix, uint32_t hint) {
    for (uint32_t suffix = 0;; ++suffix) {
      std::string cand = suffix == 0
                             ? StringPrintf("%s%u", prefix, hint)
                             : StringPrintf("%s%u_%u", prefix, hint, suffix);
      if (used.insert(cand).second) {
        return cand;
      }
    }
  }

  std::unordered_set<std::string> used;
};

struct ExistingStructField {
  uint32_t type_index = 0;
  uint32_t field_index = 0;
  ValueType field_type;
  bool mut = false;
};

bool IsAnyHierarchyStructFieldRef(const ModuleAnalysis& analysis,
                                  const ValueType& ft) {
  if (!ft.IsRef() || ft.shared || ft.exact) {
    return false;
  }
  switch (ft.kind) {
    case ValueTypeKind::kAnyRef:
    case ValueTypeKind::kEqRef:
    case ValueTypeKind::kI31Ref:
    case ValueTypeKind::kStructRef:
    case ValueTypeKind::kArrayRef:
    case ValueTypeKind::kNoneRef:
      return true;
    case ValueTypeKind::kIndexedRef:
      if (ft.type_index < analysis.types.size()) {
        const TypeDefKind dk = analysis.types[ft.type_index].kind;
        return dk == TypeDefKind::kStruct || dk == TypeDefKind::kArray;
      }
      return false;
    default:
      return false;
  }
}

std::vector<ExistingStructField> FindInlineableStructFields(
    const ModuleAnalysis& analysis) {
  std::vector<ExistingStructField> out;
  for (uint32_t ti = 0; ti < analysis.types.size(); ++ti) {
    const TypeDefInfo& td = analysis.types[ti];
    if (td.kind != TypeDefKind::kStruct || td.is_shared || td.has_descriptor ||
        td.is_descriptor) {
      continue;
    }
    for (uint32_t fi = 0; fi < td.fields.size(); ++fi) {
      const ValueType& ft = td.fields[fi].type;
      if (ft == ValueType::I32() || ft == ValueType::F64() ||
          ft.kind == ValueTypeKind::kI8 || ft.kind == ValueTypeKind::kI16 ||
          IsAnyHierarchyStructFieldRef(analysis, ft)) {
        out.push_back(ExistingStructField{ti, fi, ft, td.fields[fi].mut});
      }
    }
  }
  return out;
}

std::vector<uint32_t> FindInlineableArrays(const ModuleAnalysis& analysis) {
  std::vector<uint32_t> out;
  for (uint32_t ti = 0; ti < analysis.types.size(); ++ti) {
    const TypeDefInfo& td = analysis.types[ti];
    if (td.kind != TypeDefKind::kArray || td.is_shared || td.has_descriptor ||
        td.is_descriptor) {
      continue;
    }
    const ValueType& et = td.element_type;
    if (et == ValueType::I32() || et == ValueType::F64() ||
        et.kind == ValueTypeKind::kI8 || et.kind == ValueTypeKind::kI16) {
      out.push_back(ti);
    }
  }
  return out;
}

std::vector<uint32_t> FindMutableNumericGlobals(const ModuleAnalysis& analysis,
                                                ValueType target) {
  std::vector<uint32_t> out;
  for (uint32_t gi = 0; gi < analysis.globals.size(); ++gi) {
    const GlobalInfo& g = analysis.globals[gi];
    if (g.mut && g.type == target && !g.is_protected_loop_control) {
      out.push_back(gi);
    }
  }
  return out;
}

bool AppendCastToIndexed(uint32_t type_index, bool nullable,
                         std::vector<uint8_t>* code) {
  std::vector<uint8_t> ht;
  if (!EncodeHeapType(ValueType::IndexedRef(type_index, false), &ht)) {
    return false;
  }
  AppendOp(nullable ? kOpRefCastNull : kOpRefCast, code);
  code->insert(code->end(), ht.begin(), ht.end());
  return true;
}

bool AppendTestIndexed(uint32_t type_index, bool nullable,
                       std::vector<uint8_t>* code) {
  std::vector<uint8_t> ht;
  if (!EncodeHeapType(ValueType::IndexedRef(type_index, false), &ht)) {
    return false;
  }
  AppendOp(nullable ? kOpRefTestNull : kOpRefTest, code);
  code->insert(code->end(), ht.begin(), ht.end());
  return true;
}

bool BuildOneInlineFunc(
    const ModuleAnalysis& analysis, Random& r, InlineCandidateKind kind,
    const InlineEditTunables& cfg, bool prefer_suite_gc, bool force_ref_return,
    PendingTypes* types, NameAllocator* names, uint32_t* next_func_idx,
    std::vector<uint8_t>* pending_funcs, std::vector<uint8_t>* pending_codes,
    std::vector<uint8_t>* pending_exports,
    std::vector<uint8_t>* pending_globals, uint32_t* added_funcs,
    uint32_t* added_globals, InlineCandidateSpec* spec_out) {
  const ValueType externref = ValueType::AbstractRef(ValueTypeKind::kExternRef);
  std::vector<ValueType> params;
  std::vector<ValueType> results;
  std::vector<ValueType> locals;
  std::vector<uint8_t> code;
  std::string tag;

  auto emit_fn =
      [&](std::span<const ValueType> p, std::span<const ValueType> res,
          std::span<const ValueType> locs, std::span<const uint8_t> c,
          const char* prefix, const std::string& tname) -> bool {
    bool sig_ok = false;
    const uint32_t sig_idx = types->FindOrAddFunc(p, res, &sig_ok);
    if (!sig_ok) {
      return false;
    }
    const uint32_t fi = *next_func_idx;
    std::string exp_name = names->Next(prefix, fi);
    std::vector<uint8_t> code_entry;
    EncodeCodeEntry(locs, c, &code_entry);

    // Measure encoded body length after code size LEB prefix.
    size_t pos = 0;
    uint32_t body_len = 0;
    if (!DecodeU32Leb(code_entry, &pos, &body_len)) {
      return false;
    }

    EncodeU32Leb(sig_idx, pending_funcs);
    pending_codes->insert(pending_codes->end(), code_entry.begin(),
                          code_entry.end());
    EncodeExportEntry(exp_name, kExternalFunction, fi, pending_exports);
    *next_func_idx += 1;
    *added_funcs += 1;

    if (spec_out != nullptr) {
      spec_out->kind = kind;
      spec_out->export_name = std::move(exp_name);
      spec_out->params.assign(p.begin(), p.end());
      spec_out->results.assign(res.begin(), res.end());
      spec_out->body_bytes = body_len;
      spec_out->tag = tname;
    }
    return true;
  };

  switch (kind) {
    case InlineCandidateKind::kTfGcStruct: {
      // Zero locals and `<= max_inline_body_bytes` so both TurboFan and
      // Turbolev inline the body directly.
      std::vector<ExistingStructField> existing =
          prefer_suite_gc ? std::vector<ExistingStructField>{}
                          : FindInlineableStructFields(analysis);
      ExistingStructField target;
      bool use_existing = !existing.empty() && r.Coin();
      if (use_existing) {
        target = r.Pick(existing);
      } else {
        bool ok = false;
        const uint32_t st_idx = types->FindOrAddSuiteStruct(&ok);
        if (!ok) {
          return false;
        }
        target = ExistingStructField{st_idx, 0, ValueType::I32(), true};
        if (force_ref_return || r.Coin()) {
          target.field_index = 2;
          target.field_type = ValueType::AbstractRef(ValueTypeKind::kEqRef);
          target.mut = true;
        }
      }
      const bool cast_null = r.Coin();
      const bool emit_set = !force_ref_return && target.mut &&
                            target.field_type == ValueType::I32() && r.Coin();

      if (force_ref_return && !use_existing && target.type_index < 64) {
        // Mutates field 0 and extracts child GC ref from field 2 within 30B.
        params = {externref, ValueType::I32()};
        results = {externref};
        AppendLocalGet(0, &code);
        AppendOp(kOpAnyConvertExtern, &code);
        if (!AppendCastToIndexed(target.type_index, true, &code)) {
          return false;
        }
        AppendLocalGet(1, &code);
        AppendOp(kOpStructSet, &code);
        EncodeU32Leb(target.type_index, &code);
        EncodeU32Leb(0, &code);
        AppendLocalGet(0, &code);
        AppendOp(kOpAnyConvertExtern, &code);
        if (!AppendCastToIndexed(target.type_index, true, &code)) {
          return false;
        }
        AppendOp(kOpStructGet, &code);
        EncodeU32Leb(target.type_index, &code);
        EncodeU32Leb(2, &code);
        AppendOp(kOpExternConvertAny, &code);
        AppendEnd(&code);
        if (1 + code.size() >
            static_cast<size_t>(std::max(0, cfg.max_inline_body_bytes))) {
          code.clear();
          params = {externref};
          results = {externref};
          AppendLocalGet(0, &code);
          AppendOp(kOpAnyConvertExtern, &code);
          if (!AppendCastToIndexed(target.type_index, true, &code)) {
            return false;
          }
          AppendOp(kOpStructGet, &code);
          EncodeU32Leb(target.type_index, &code);
          EncodeU32Leb(2, &code);
          AppendOp(kOpExternConvertAny, &code);
          AppendEnd(&code);
        }
        tag = "tf-struct-rw";
      } else if (emit_set) {
        params = {externref, ValueType::I32()};
        results = {externref};
        AppendLocalGet(0, &code);
        AppendOp(kOpAnyConvertExtern, &code);
        if (!AppendCastToIndexed(target.type_index, cast_null, &code)) {
          return false;
        }
        AppendLocalGet(1, &code);
        AppendOp(kOpStructSet, &code);
        EncodeU32Leb(target.type_index, &code);
        EncodeU32Leb(target.field_index, &code);
        AppendLocalGet(0, &code);
        AppendEnd(&code);
        tag = "tf-struct-set";
      } else if (target.field_type.IsRef()) {
        params = {externref};
        results = {externref};
        AppendLocalGet(0, &code);
        AppendOp(kOpAnyConvertExtern, &code);
        if (!AppendCastToIndexed(target.type_index, cast_null, &code)) {
          return false;
        }
        AppendOp(kOpStructGet, &code);
        EncodeU32Leb(target.type_index, &code);
        EncodeU32Leb(target.field_index, &code);
        AppendOp(kOpExternConvertAny, &code);
        AppendEnd(&code);
        tag = "tf-struct-ref";
      } else {
        params = {externref};
        results = {target.field_type.Unpacked()};
        AppendLocalGet(0, &code);
        AppendOp(kOpAnyConvertExtern, &code);
        if (!AppendCastToIndexed(target.type_index, cast_null, &code)) {
          return false;
        }
        uint32_t get_op = kOpStructGet;
        if (target.field_type.IsPacked()) {
          get_op = r.Coin() ? kOpStructGetS : kOpStructGetU;
        }
        AppendOp(get_op, &code);
        EncodeU32Leb(target.type_index, &code);
        EncodeU32Leb(target.field_index, &code);
        AppendEnd(&code);
        tag = "tf-struct-get";
      }

      // 1 byte holds the zero local-group count (`0x00`).
      if (1 + code.size() >
          static_cast<size_t>(std::max(0, cfg.max_inline_body_bytes))) {
        return false;
      }
      return emit_fn(params, results, locals, code, "inl_s_", tag);
    }

    case InlineCandidateKind::kTfGcArray: {
      std::vector<uint32_t> existing = prefer_suite_gc
                                           ? std::vector<uint32_t>{}
                                           : FindInlineableArrays(analysis);
      uint32_t arr_ti = TypeDefInfo::kNoTypeIndex;
      ValueType elem_type = ValueType::I32();
      bool mut = true;
      if (!existing.empty() && r.Coin()) {
        arr_ti = r.Pick(existing);
        elem_type = analysis.types[arr_ti].element_type;
        mut = analysis.types[arr_ti].element_mut;
      } else {
        bool ok = false;
        arr_ti = types->FindOrAddSuiteArray(&ok);
        if (!ok) {
          return false;
        }
      }
      const bool cast_null = r.Coin();
      const uint32_t mode = static_cast<uint32_t>(r.Index(3));
      if (mode == 0) {
        params = {externref};
        results = {ValueType::I32()};
        AppendLocalGet(0, &code);
        AppendOp(kOpAnyConvertExtern, &code);
        if (!AppendCastToIndexed(arr_ti, cast_null, &code)) {
          return false;
        }
        AppendOp(kOpArrayLen, &code);
        AppendEnd(&code);
        tag = "tf-array-len";
      } else if (mode == 1 && mut && elem_type == ValueType::I32()) {
        params = {externref, ValueType::I32(), ValueType::I32()};
        results = {};
        AppendLocalGet(0, &code);
        AppendOp(kOpAnyConvertExtern, &code);
        if (!AppendCastToIndexed(arr_ti, cast_null, &code)) {
          return false;
        }
        AppendLocalGet(1, &code);
        AppendLocalGet(2, &code);
        AppendOp(kOpArraySet, &code);
        EncodeU32Leb(arr_ti, &code);
        AppendEnd(&code);
        tag = "tf-array-set";
      } else {
        params = {externref, ValueType::I32()};
        results = {elem_type.Unpacked()};
        AppendLocalGet(0, &code);
        AppendOp(kOpAnyConvertExtern, &code);
        if (!AppendCastToIndexed(arr_ti, cast_null, &code)) {
          return false;
        }
        AppendLocalGet(1, &code);
        uint32_t get_op = kOpArrayGet;
        if (elem_type.IsPacked()) {
          get_op = r.Coin() ? kOpArrayGetS : kOpArrayGetU;
        }
        AppendOp(get_op, &code);
        EncodeU32Leb(arr_ti, &code);
        AppendEnd(&code);
        tag = "tf-array-get";
      }
      if (1 + code.size() >
          static_cast<size_t>(std::max(0, cfg.max_inline_body_bytes))) {
        return false;
      }
      return emit_fn(params, results, locals, code, "inl_a_", tag);
    }

    case InlineCandidateKind::kTlArithConv: {
      if (r.Coin()) {
        // Exercises all 4 scalar parameter conversion kinds (`i32`, `i64`,
        // `f32`, `f64`).
        params = {ValueType::I32(), ValueType::I64(), ValueType::F32(),
                  ValueType::F64()};
        results = {ValueType::F64()};
        AppendLocalGet(0, &code);
        AppendOp(kOpF64SConvertI32, &code);
        AppendLocalGet(1, &code);
        AppendOp(kOpF64SConvertI64, &code);
        AppendOp(kOpF64Add, &code);
        AppendLocalGet(2, &code);
        AppendOp(kOpF64ConvertF32, &code);
        AppendOp(kOpF64Add, &code);
        AppendLocalGet(3, &code);
        AppendOp(kOpF64Add, &code);
        AppendOp(kOpF64Abs, &code);
        AppendEnd(&code);
        tag = "tl-conv4";
      } else {
        // Scalar arithmetic, local access and global read/write for Turbolev.
        params = {ValueType::I32(), ValueType::I32()};
        results = {ValueType::I32()};
        locals = {ValueType::I32()};

        uint32_t gi = TypeDefInfo::kNoTypeIndex;
        const size_t saved_globals_size = pending_globals->size();
        const uint32_t saved_added_globals = *added_globals;
        std::vector<uint32_t> i32_globals =
            FindMutableNumericGlobals(analysis, ValueType::I32());
        if (!i32_globals.empty()) {
          gi = r.Pick(i32_globals);
        } else if (analysis.num_globals + *added_globals <
                   static_cast<uint32_t>(std::max(0, cfg.max_globals))) {
          gi = analysis.num_globals + *added_globals;
          *added_globals += 1;
          EncodeValueType(ValueType::I32(), pending_globals);
          pending_globals->push_back(0x01);
          AppendI32Const(1, pending_globals);
          AppendEnd(pending_globals);
        }

        AppendLocalGet(0, &code);
        AppendLocalGet(1, &code);
        AppendOp(kOpI32Xor, &code);
        AppendI32Const(3, &code);
        AppendOp(kOpI32Shl, &code);
        AppendLocalTee(2, &code);
        AppendOp(kOpI32Clz, &code);
        AppendLocalGet(2, &code);
        AppendOp(kOpI32Add, &code);
        if (gi != TypeDefInfo::kNoTypeIndex) {
          AppendOp(kOpGlobalGet, &code);
          EncodeU32Leb(gi, &code);
          AppendOp(kOpI32Add, &code);
          AppendLocalTee(2, &code);
          AppendOp(kOpGlobalSet, &code);
          EncodeU32Leb(gi, &code);
          AppendLocalGet(2, &code);
        }
        AppendEnd(&code);
        tag = "tl-arith";
        if (!emit_fn(params, results, locals, code, "inl_tl_", tag)) {
          pending_globals->resize(saved_globals_size);
          *added_globals = saved_added_globals;
          return false;
        }
        return true;
      }
      return emit_fn(params, results, locals, code, "inl_tl_", tag);
    }

    case InlineCandidateKind::kTlI31Gc: {
      const uint32_t variant = static_cast<uint32_t>(r.Index(3));
      if (variant == 0) {
        bool ok = false;
        const uint32_t st_idx = types->FindOrAddSuiteStruct(&ok);
        if (!ok) {
          return false;
        }
        params = {externref, ValueType::I32()};
        results = {externref};
        AppendLocalGet(0, &code);
        AppendOp(kOpAnyConvertExtern, &code);
        if (!AppendTestIndexed(st_idx, true, &code)) {
          return false;
        }
        AppendLocalGet(1, &code);
        AppendOp(kOpI32Add, &code);
        AppendOp(kOpRefI31, &code);
        AppendOp(kOpExternConvertAny, &code);
        AppendEnd(&code);
        tag = "tl-i31-test";
      } else if (variant == 1) {
        std::vector<uint8_t> eq_ht;
        if (!EncodeHeapType(ValueType::AbstractRef(ValueTypeKind::kEqRef, true),
                            &eq_ht)) {
          return false;
        }
        params = {externref, externref};
        results = {ValueType::I32()};
        AppendLocalGet(0, &code);
        AppendOp(kOpAnyConvertExtern, &code);
        AppendOp(kOpRefCastNull, &code);
        code.insert(code.end(), eq_ht.begin(), eq_ht.end());
        AppendLocalGet(1, &code);
        AppendOp(kOpAnyConvertExtern, &code);
        AppendOp(kOpRefCastNull, &code);
        code.insert(code.end(), eq_ht.begin(), eq_ht.end());
        AppendOp(kOpRefEq, &code);
        AppendEnd(&code);
        tag = "tl-ref-eq";
      } else {
        std::vector<uint8_t> i31_ht;
        if (!EncodeHeapType(
                ValueType::AbstractRef(ValueTypeKind::kI31Ref, true),
                &i31_ht)) {
          return false;
        }
        params = {externref};
        results = {ValueType::I32()};
        AppendLocalGet(0, &code);
        AppendOp(kOpAnyConvertExtern, &code);
        AppendOp(kOpRefCastNull, &code);
        code.insert(code.end(), i31_ht.begin(), i31_ht.end());
        AppendOp(kOpI31GetS, &code);
        AppendEnd(&code);
        tag = "tl-i31-get";
      }
      return emit_fn(params, results, locals, code, "inl_gc_", tag);
    }

    case InlineCandidateKind::kBoundarySize: {
      if (r.Coin()) {
        // Right past TurboFan's `kMaxWasmInlineeSize = 30` threshold while
        // still using only zero-local TurboFan-supported ops so Turbolev still
        // inlines it.
        bool ok = false;
        const uint32_t st_idx = types->FindOrAddSuiteStruct(&ok);
        if (!ok) {
          return false;
        }
        params = {externref};
        results = {ValueType::I32()};
        if (cfg.max_inline_body_bytes < 0 ||
            cfg.boundary_near_extra_bytes < 1) {
          return false;
        }
        const size_t min_body =
            static_cast<size_t>(cfg.max_inline_body_bytes) + 1;
        const size_t target_body =
            min_body + static_cast<size_t>(cfg.boundary_near_extra_bytes);
        while (1 + code.size() + 14 < target_body) {
          AppendLocalGet(0, &code);
          AppendOp(kOpDrop, &code);
        }
        AppendLocalGet(0, &code);
        AppendOp(kOpAnyConvertExtern, &code);
        if (!AppendCastToIndexed(st_idx, true, &code)) {
          return false;
        }
        AppendOp(kOpStructGet, &code);
        EncodeU32Leb(st_idx, &code);
        EncodeU32Leb(0, &code);
        AppendEnd(&code);
        tag = "bnd-size-near";
      } else {
        // Large leaf body exceeding `cfg.boundary_large_bytes`.
        if (cfg.boundary_large_bytes < 16) {
          return false;
        }
        params = {ValueType::I32()};
        results = {ValueType::I32()};
        const size_t target = static_cast<size_t>(cfg.boundary_large_bytes);
        AppendLocalGet(0, &code);
        while (1 + code.size() + 1 < target) {
          AppendI32Const(1, &code);
          AppendOp(kOpI32Add, &code);
        }
        AppendEnd(&code);
        tag = "bnd-size-large";
      }
      return emit_fn(params, results, locals, code, "bnd_sz_", tag);
    }

    case InlineCandidateKind::kBoundaryOp: {
      // Unsupported ops inside an otherwise small inlineable wrapper function.
      std::vector<uint32_t> choices = {0, 1, 2};
      if (!analysis.memories.empty() && !analysis.memories[0].is_shared &&
          !analysis.memories[0].is_memory64 &&
          analysis.memories[0].initial_pages > 0) {
        choices.push_back(3);
      }
      const uint32_t c = r.Pick(choices);
      params = {ValueType::I32(), ValueType::I32()};
      results = {ValueType::I32()};
      if (c == 0) {
        AppendLocalGet(0, &code);
        AppendLocalGet(1, &code);
        AppendLocalGet(0, &code);
        AppendOp(kOpSelect, &code);
        AppendEnd(&code);
        tag = "bnd-op-select";
      } else if (c == 1) {
        AppendLocalGet(0, &code);
        AppendLocalGet(1, &code);
        AppendI32Const(1, &code);
        AppendOp(kOpI32Or, &code);
        AppendOp(kOpI32DivS, &code);
        AppendEnd(&code);
        tag = "bnd-op-div";
      } else if (c == 2) {
        AppendOp(kOpBlock, &code);
        EncodeBlockType(ValueType::I32(), &code);
        AppendLocalGet(0, &code);
        AppendLocalGet(1, &code);
        AppendOp(kOpI32Add, &code);
        AppendEnd(&code);
        AppendEnd(&code);
        tag = "bnd-op-block";
      } else {
        params = {ValueType::I32()};
        AppendI32Const(0, &code);
        AppendOp(kOpI32LoadMem, &code);
        code.push_back(0x02);
        EncodeU32Leb(0, &code);
        AppendLocalGet(0, &code);
        AppendOp(kOpI32Xor, &code);
        AppendEnd(&code);
        tag = "bnd-op-load";
      }
      return emit_fn(params, results, locals, code, "bnd_op_", tag);
    }

    case InlineCandidateKind::kBoundarySig: {
      if (r.Coin()) {
        // Concrete typed GC parameter prevents JS-to-Wasm wrapper inlining.
        bool ok = false;
        const uint32_t st_idx = types->FindOrAddSuiteStruct(&ok);
        if (!ok) {
          return false;
        }
        params = {ValueType::IndexedRef(st_idx, true)};
        results = {ValueType::I32()};
        AppendLocalGet(0, &code);
        AppendOp(kOpStructGet, &code);
        EncodeU32Leb(st_idx, &code);
        EncodeU32Leb(0, &code);
        AppendEnd(&code);
        tag = "bnd-sig-gcref";
      } else {
        // Multi-value return prevents JS-to-Wasm wrapper inlining.
        params = {ValueType::I32(), ValueType::I32()};
        results = {ValueType::I32(), ValueType::I32()};
        AppendLocalGet(0, &code);
        AppendLocalGet(1, &code);
        AppendEnd(&code);
        tag = "bnd-sig-multi";
      }
      return emit_fn(params, results, locals, code, "bnd_sg_", tag);
    }
  }
  return false;
}

bool BuildGcProducerFunc(const ModuleAnalysis& analysis, bool array_producer,
                         PendingTypes* types, NameAllocator* names,
                         uint32_t* next_func_idx,
                         std::vector<uint8_t>* pending_funcs,
                         std::vector<uint8_t>* pending_codes,
                         std::vector<uint8_t>* pending_exports,
                         uint32_t* added_funcs, std::string* exp_name_out) {
  (void)analysis;
  const ValueType externref = ValueType::AbstractRef(ValueTypeKind::kExternRef);
  std::vector<uint8_t> code;
  if (!array_producer) {
    bool ok = false;
    const uint32_t st_idx = types->FindOrAddSuiteStruct(&ok);
    if (!ok) {
      return false;
    }
    AppendI32Const(17, &code);
    AppendF64Const(1.5, &code);
    AppendOp(kOpStructNewDefault, &code);
    EncodeU32Leb(st_idx, &code);
    AppendOp(kOpStructNew, &code);
    EncodeU32Leb(st_idx, &code);
    AppendOp(kOpExternConvertAny, &code);
    AppendEnd(&code);
  } else {
    bool ok = false;
    const uint32_t arr_idx = types->FindOrAddSuiteArray(&ok);
    if (!ok) {
      return false;
    }
    AppendI32Const(4, &code);
    AppendOp(kOpArrayNewDefault, &code);
    EncodeU32Leb(arr_idx, &code);
    AppendOp(kOpExternConvertAny, &code);
    AppendEnd(&code);
  }

  const std::array<ValueType, 1> results = {{externref}};
  bool sig_ok = false;
  const uint32_t sig_idx = types->FindOrAddFunc({}, results, &sig_ok);
  if (!sig_ok) {
    return false;
  }
  const uint32_t fi = *next_func_idx;
  std::string exp_name =
      names->Next(array_producer ? "inl_mka_" : "inl_mks_", fi);
  std::vector<uint8_t> code_entry;
  EncodeCodeEntry({}, code, &code_entry);
  EncodeU32Leb(sig_idx, pending_funcs);
  pending_codes->insert(pending_codes->end(), code_entry.begin(),
                        code_entry.end());
  EncodeExportEntry(exp_name, kExternalFunction, fi, pending_exports);
  *next_func_idx += 1;
  *added_funcs += 1;
  *exp_name_out = std::move(exp_name);
  return true;
}

void EncodeFuncSig(std::span<const ValueType> params,
                   std::span<const ValueType> results,
                   std::vector<uint8_t>* out) {
  (void)EncodeFuncTypeBody(params, results, out);
}

void EncodeFuncImport(const std::string& mod, const std::string& field,
                      uint32_t sig_idx, std::vector<uint8_t>* out) {
  EncodeUtf8Name(mod, out);
  EncodeUtf8Name(field, out);
  out->push_back(kExternalFunction);
  EncodeU32Leb(sig_idx, out);
}

void EncodeGlobalImport(const std::string& mod, const std::string& field,
                        ValueType type, bool mut, std::vector<uint8_t>* out) {
  EncodeUtf8Name(mod, out);
  EncodeUtf8Name(field, out);
  out->push_back(kExternalGlobal);
  EncodeValueType(type, out);
  out->push_back(mut ? 0x01 : 0x00);
}

}  // namespace

bool BuildInlineCandidateEdit(const ModuleAnalysis& analysis, Random& r,
                              const InlineEditTunables& cfg,
                              ModuleEditPlan* plan, std::string* detail,
                              InlineCandidateSpec* spec_out) {
  if (plan == nullptr || cfg.max_inline_body_bytes < 0 ||
      analysis.num_defined_functions >=
          static_cast<uint32_t>(std::max(1, cfg.max_defined_functions)) ||
      analysis.export_names.size() >=
          static_cast<size_t>(std::max(1, cfg.max_exports))) {
    return false;
  }

  static constexpr std::array<InlineCandidateKind, 7> kKinds = {{
      InlineCandidateKind::kTfGcStruct,
      InlineCandidateKind::kTfGcArray,
      InlineCandidateKind::kTlArithConv,
      InlineCandidateKind::kTlI31Gc,
      InlineCandidateKind::kBoundarySize,
      InlineCandidateKind::kBoundaryOp,
      InlineCandidateKind::kBoundarySig,
  }};
  const InlineCandidateKind kind = kKinds[r.Index(kKinds.size())];

  PendingTypes types(analysis,
                     static_cast<uint32_t>(std::max(1, cfg.max_types)));
  NameAllocator names(analysis);
  uint32_t next_func_idx = analysis.num_functions;
  uint32_t added_funcs = 0;
  uint32_t added_globals = 0;
  std::vector<uint8_t> funcs_payload;
  std::vector<uint8_t> codes_payload;
  std::vector<uint8_t> exports_payload;
  std::vector<uint8_t> globals_payload;

  InlineCandidateSpec local_spec;
  if (!BuildOneInlineFunc(analysis, r, kind, cfg, false, false, &types, &names,
                          &next_func_idx, &funcs_payload, &codes_payload,
                          &exports_payload, &globals_payload, &added_funcs,
                          &added_globals, &local_spec)) {
    return false;
  }

  types.Flush(plan);
  if (added_globals > 0) {
    plan->appends.push_back(VectorSectionAppend{kSectionGlobal, added_globals,
                                                std::move(globals_payload)});
  }
  plan->appends.push_back(VectorSectionAppend{kSectionFunction, added_funcs,
                                              std::move(funcs_payload)});
  plan->appends.push_back(
      VectorSectionAppend{kSectionCode, added_funcs, std::move(codes_payload)});
  plan->appends.push_back(VectorSectionAppend{kSectionExport, added_funcs,
                                              std::move(exports_payload)});

  if (detail != nullptr) {
    *detail =
        StringPrintf("add-inline %s %s (%uB)", local_spec.tag.c_str(),
                     local_spec.export_name.c_str(), local_spec.body_bytes);
  }
  if (spec_out != nullptr) {
    *spec_out = std::move(local_spec);
  }
  return true;
}

bool AppendInlineCandidateSuite(std::span<const uint8_t> module_bytes,
                                const ModuleAnalysis& analysis, Random& r,
                                const InlineEditTunables& cfg,
                                InlineSuiteResult* out) {
  if (out == nullptr || cfg.max_module_bytes <= 0 ||
      cfg.max_inline_body_bytes < 0 || cfg.max_globals < 0) {
    return false;
  }
  const uint32_t max_funcs =
      static_cast<uint32_t>(std::max(1, cfg.max_defined_functions));
  const size_t max_exports = static_cast<size_t>(std::max(1, cfg.max_exports));
  const size_t max_module_bytes = static_cast<size_t>(cfg.max_module_bytes);
  if (analysis.num_defined_functions >= max_funcs ||
      analysis.export_names.size() >= max_exports ||
      module_bytes.size() >= max_module_bytes) {
    return false;
  }

  // Track slots inside both `analysis` and newly created suite functions.
  uint32_t def_budget = max_funcs - analysis.num_defined_functions;
  size_t exp_budget = max_exports - analysis.export_names.size();
  const size_t room = std::min<size_t>(def_budget, exp_budget);
  if (room < static_cast<size_t>(std::max(1, cfg.min_suite_room))) {
    return false;
  }

  PendingTypes types(analysis,
                     static_cast<uint32_t>(std::max(1, cfg.max_types)));
  NameAllocator names(analysis);
  uint32_t next_func_idx = analysis.num_functions;
  uint32_t added_funcs = 0;
  uint32_t added_globals = 0;
  std::vector<uint8_t> funcs_payload;
  std::vector<uint8_t> codes_payload;
  std::vector<uint8_t> exports_payload;
  std::vector<uint8_t> globals_payload;

  auto has_slot = [&]() { return added_funcs < room; };

  InlineSuiteResult local;

  // Build GC struct and array producers first when room allows.
  if (has_slot()) {
    BuildGcProducerFunc(analysis, false, &types, &names, &next_func_idx,
                        &funcs_payload, &codes_payload, &exports_payload,
                        &added_funcs, &local.gc_producer_export);
  }
  if (has_slot() &&
      room >= static_cast<size_t>(std::max(1, cfg.array_producer_min_room))) {
    BuildGcProducerFunc(analysis, true, &types, &names, &next_func_idx,
                        &funcs_payload, &codes_payload, &exports_payload,
                        &added_funcs, &local.gc_arr_producer_export);
  }

  // Emit core inline targets across both compilers.
  struct TargetPlan {
    InlineCandidateKind kind;
    std::string* slot;
  };
  std::vector<TargetPlan> core = {
      {InlineCandidateKind::kTfGcStruct, &local.tf_struct_export},
      {InlineCandidateKind::kTfGcArray, &local.tf_array_export},
      {InlineCandidateKind::kTlArithConv, &local.tl_arith_export},
      {InlineCandidateKind::kTlI31Gc, &local.tl_i31_export},
  };
  for (const TargetPlan& tp : core) {
    if (!has_slot()) {
      break;
    }
    InlineCandidateSpec spec;
    const bool force_ref = (tp.kind == InlineCandidateKind::kTfGcStruct);
    if (BuildOneInlineFunc(analysis, r, tp.kind, cfg, true, force_ref, &types,
                           &names, &next_func_idx, &funcs_payload,
                           &codes_payload, &exports_payload, &globals_payload,
                           &added_funcs, &added_globals, &spec)) {
      if (CanPassZeroArgScalarOrExtern(
              spec.results.empty() ? ValueType::I32() : spec.results[0])) {
        *tp.slot = std::move(spec.export_name);
      }
    }
  }

  // Emit up to 3 boundary cases (size, unsupported op, unsupported signature).
  static constexpr std::array<InlineCandidateKind, 3> kBoundaries = {{
      InlineCandidateKind::kBoundarySize,
      InlineCandidateKind::kBoundaryOp,
      InlineCandidateKind::kBoundarySig,
  }};
  for (InlineCandidateKind bk : kBoundaries) {
    if (!has_slot()) {
      break;
    }
    InlineCandidateSpec spec;
    if (BuildOneInlineFunc(analysis, r, bk, cfg, true, false, &types, &names,
                           &next_func_idx, &funcs_payload, &codes_payload,
                           &exports_payload, &globals_payload, &added_funcs,
                           &added_globals, &spec)) {
      local.boundary_exports.push_back(std::move(spec.export_name));
    }
  }

  if (added_funcs == 0) {
    return false;
  }

  ModuleEditPlan plan;
  types.Flush(&plan);
  if (added_globals > 0) {
    plan.appends.push_back(VectorSectionAppend{kSectionGlobal, added_globals,
                                               std::move(globals_payload)});
  }
  plan.appends.push_back(VectorSectionAppend{kSectionFunction, added_funcs,
                                             std::move(funcs_payload)});
  plan.appends.push_back(
      VectorSectionAppend{kSectionCode, added_funcs, std::move(codes_payload)});
  plan.appends.push_back(VectorSectionAppend{kSectionExport, added_funcs,
                                             std::move(exports_payload)});

  std::vector<uint8_t> edited;
  std::string err;
  if (!ApplyModuleSectionEdits(module_bytes, analysis, plan, &edited, &err)) {
    REDLINE_VLOG("wasm", "AppendInlineCandidateSuite edit failed: %s",
                 err.c_str());
    return false;
  }
  if (edited.size() > max_module_bytes ||
      AnalyzeModule(edited, &err) == nullptr) {
    REDLINE_VLOG("wasm", "AppendInlineCandidateSuite analyze failed: %s",
                 err.c_str());
    return false;
  }
  local.bytes = std::move(edited);
  *out = std::move(local);
  return true;
}

std::vector<uint8_t> BuildWellKnownImportsModule() {
  const ValueType externref = ValueType::AbstractRef(ValueTypeKind::kExternRef);
  const ValueType nn_externref =
      ValueType::AbstractRef(ValueTypeKind::kExternRef, false);
  const ValueType i32 = ValueType::I32();
  const ValueType i64 = ValueType::I64();
  const ValueType f32 = ValueType::F32();
  const ValueType f64 = ValueType::F64();

  std::vector<uint8_t> mod = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};

  // Type section (15 function signatures: T0..T14).
  std::vector<uint8_t> types;
  EncodeU32Leb(15, &types);
  EncodeFuncSig(std::array<ValueType, 1>{externref},
                std::array<ValueType, 1>{nn_externref}, &types);  // T0
  EncodeFuncSig(std::array<ValueType, 1>{f64}, std::array<ValueType, 1>{f64},
                &types);  // T1
  EncodeFuncSig(std::array<ValueType, 2>{f64, f64},
                std::array<ValueType, 1>{f64}, &types);  // T2
  EncodeFuncSig(std::array<ValueType, 2>{i32, i32},
                std::array<ValueType, 1>{externref}, &types);  // T3
  EncodeFuncSig(std::array<ValueType, 1>{f64},
                std::array<ValueType, 1>{externref}, &types);  // T4
  EncodeFuncSig(std::array<ValueType, 1>{externref},
                std::array<ValueType, 1>{externref}, &types);  // T5
  EncodeFuncSig(std::array<ValueType, 3>{externref, externref, i32},
                std::array<ValueType, 1>{i32}, &types);  // T6
  EncodeFuncSig(std::array<ValueType, 3>{externref, i32, i32},
                std::array<ValueType, 1>{i32}, &types);  // T7
  EncodeFuncSig(std::array<ValueType, 4>{externref, i32, i32, i32}, {},
                &types);  // T8
  EncodeFuncSig(std::array<ValueType, 3>{externref, i32, i32},
                std::array<ValueType, 1>{f64}, &types);  // T9
  EncodeFuncSig(std::array<ValueType, 1>{externref},
                std::array<ValueType, 1>{f64}, &types);  // T10
  EncodeFuncSig(
      std::array<ValueType, 7>{externref, i32, i32, i64, i64, f32, f64},
      std::array<ValueType, 1>{f64}, &types);  // T11
  EncodeFuncSig(std::array<ValueType, 2>{f64, i32},
                std::array<ValueType, 1>{f64}, &types);  // T12
  EncodeFuncSig(std::array<ValueType, 3>{externref, externref, i32},
                std::array<ValueType, 1>{i32}, &types);  // T13
  EncodeFuncSig(std::array<ValueType, 2>{externref, i32},
                std::array<ValueType, 1>{f64}, &types);  // T14
  AppendSection(kSectionType, types, &mod);

  // Import section: 16 functions (#0..#15) + 1 imported string constant (#0).
  std::vector<uint8_t> imports;
  EncodeU32Leb(17, &imports);
  EncodeFuncImport("wasm:js-string", "cast", 0, &imports);        // f0
  EncodeFuncImport("m", "sin", 1, &imports);                      // f1
  EncodeFuncImport("m", "cos", 1, &imports);                      // f2
  EncodeFuncImport("m", "sqrt", 1, &imports);                     // f3
  EncodeFuncImport("m", "log", 1, &imports);                      // f4
  EncodeFuncImport("m", "pow", 2, &imports);                      // f5
  EncodeFuncImport("m", "atan2", 2, &imports);                    // f6
  EncodeFuncImport("m", "i2s", 3, &imports);                      // f7
  EncodeFuncImport("m", "d2s", 4, &imports);                      // f8
  EncodeFuncImport("m", "toLower", 5, &imports);                  // f9
  EncodeFuncImport("m", "indexOf", 6, &imports);                  // f10
  EncodeFuncImport("m", "dvGet32", 7, &imports);                  // f11
  EncodeFuncImport("m", "dvSet32", 8, &imports);                  // f12
  EncodeFuncImport("m", "dvGet64", 9, &imports);                  // f13
  EncodeFuncImport("m", "dvLen", 10, &imports);                   // f14
  EncodeFuncImport("m", "fastApi", 11, &imports);                 // f15
  EncodeGlobalImport("c", "abc", nn_externref, false, &imports);  // g0
  AppendSection(kSectionImport, imports, &mod);

  // Function section: 4 exports (`run_math`, `run_str`, `run_dv`, `run_fast`).
  std::vector<uint8_t> funcs;
  EncodeU32Leb(4, &funcs);
  EncodeU32Leb(12, &funcs);  // f16: run_math
  EncodeU32Leb(13, &funcs);  // f17: run_str
  EncodeU32Leb(14, &funcs);  // f18: run_dv
  EncodeU32Leb(14, &funcs);  // f19: run_fast
  AppendSection(kSectionFunction, funcs, &mod);

  // Export section.
  std::vector<uint8_t> exports;
  EncodeU32Leb(4, &exports);
  EncodeExportEntry("run_math", kExternalFunction, 16, &exports);
  EncodeExportEntry("run_str", kExternalFunction, 17, &exports);
  EncodeExportEntry("run_dv", kExternalFunction, 18, &exports);
  EncodeExportEntry("run_fast", kExternalFunction, 19, &exports);
  AppendSection(kSectionExport, exports, &mod);

  // Code section.
  std::vector<uint8_t> codes;
  EncodeU32Leb(4, &codes);

  // f16: run_math(f64, i32) -> f64.
  {
    std::vector<uint8_t> c;
    AppendLocalGet(0, &c);
    AppendCall(1, &c);  // sin
    AppendLocalGet(0, &c);
    AppendCall(2, &c);  // cos
    AppendOp(kOpF64Add, &c);
    AppendLocalGet(0, &c);
    AppendOp(kOpF64Abs, &c);
    AppendF64Const(1.0, &c);
    AppendOp(kOpF64Add, &c);
    AppendCall(3, &c);  // sqrt
    AppendOp(kOpF64Add, &c);
    AppendLocalGet(0, &c);
    AppendOp(kOpF64Abs, &c);
    AppendF64Const(1.0, &c);
    AppendOp(kOpF64Add, &c);
    AppendCall(4, &c);  // log
    AppendOp(kOpF64Add, &c);
    AppendLocalGet(0, &c);
    AppendF64Const(2.0, &c);
    AppendCall(5, &c);  // pow
    AppendOp(kOpF64Add, &c);
    AppendLocalGet(0, &c);
    AppendF64Const(1.0, &c);
    AppendCall(6, &c);  // atan2
    AppendOp(kOpF64Add, &c);
    AppendLocalGet(1, &c);
    AppendI32Const(10, &c);
    AppendCall(7, &c);  // i2s
    AppendOp(kOpDrop, &c);
    AppendLocalGet(0, &c);
    AppendCall(8, &c);  // d2s
    AppendOp(kOpDrop, &c);
    AppendEnd(&c);
    EncodeCodeEntry({}, c, &codes);
  }

  // f17: run_str(externref, externref, i32) -> i32.
  {
    std::vector<uint8_t> c;
    AppendLocalGet(0, &c);
    AppendCall(0, &c);  // explicit js-string:cast
    AppendCall(9, &c);  // toLower
    AppendOp(kOpDrop, &c);
    AppendOp(kOpGlobalGet, &c);
    EncodeU32Leb(0, &c);  // imported string constant
    AppendCall(0, &c);    // explicit js-string:cast
    AppendCall(9, &c);    // toLower
    AppendOp(kOpDrop, &c);
    AppendLocalGet(0, &c);
    AppendCall(0, &c);  // explicit js-string:cast
    AppendLocalGet(1, &c);
    AppendCall(0, &c);  // explicit js-string:cast
    AppendLocalGet(2, &c);
    AppendCall(10, &c);  // indexOf
    AppendEnd(&c);
    EncodeCodeEntry({}, c, &codes);
  }

  // f18: run_dv(externref, i32) -> f64.
  {
    std::vector<uint8_t> c;
    AppendLocalGet(0, &c);
    AppendI32Const(0, &c);
    AppendLocalGet(1, &c);
    AppendI32Const(1, &c);
    AppendCall(12, &c);  // dvSet32
    AppendLocalGet(0, &c);
    AppendI32Const(0, &c);
    AppendI32Const(1, &c);
    AppendCall(11, &c);  // dvGet32
    AppendOp(kOpF64SConvertI32, &c);
    AppendLocalGet(0, &c);
    AppendI32Const(8, &c);
    AppendI32Const(1, &c);
    AppendCall(13, &c);  // dvGet64
    AppendOp(kOpF64Add, &c);
    AppendLocalGet(0, &c);
    AppendCall(14, &c);  // dvLen
    AppendOp(kOpF64Add, &c);
    AppendEnd(&c);
    EncodeCodeEntry({}, c, &codes);
  }

  // f19: run_fast(externref, i32) -> f64.
  {
    std::vector<uint8_t> c;
    AppendLocalGet(0, &c);
    AppendLocalGet(1, &c);
    AppendLocalGet(1, &c);
    AppendLocalGet(1, &c);
    AppendOp(kOpI64SConvertI32, &c);
    AppendLocalGet(1, &c);
    AppendOp(kOpI64SConvertI32, &c);
    AppendF32Const(1.5f, &c);
    AppendF64Const(2.5, &c);
    AppendCall(15, &c);  // FastCAPI add_all_no_options
    AppendEnd(&c);
    EncodeCodeEntry({}, c, &codes);
  }

  AppendSection(kSectionCode, codes, &mod);
  return mod;
}

std::vector<uint8_t> BuildStringRefWkiModule() {
  const ValueType strref =
      ValueType::AbstractRef(ValueTypeKind::kStringRef, true);
  const ValueType f64 = ValueType::F64();
  std::vector<uint8_t> mod = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};

  std::vector<uint8_t> types;
  EncodeU32Leb(2, &types);
  EncodeFuncSig(std::array<ValueType, 1>{strref}, std::array<ValueType, 1>{f64},
                &types);  // T0
  EncodeFuncSig(std::array<ValueType, 1>{strref},
                std::array<ValueType, 1>{strref}, &types);  // T1
  AppendSection(kSectionType, types, &mod);

  std::vector<uint8_t> imports;
  EncodeU32Leb(2, &imports);
  EncodeFuncImport("m", "parseFloat", 0, &imports);
  EncodeFuncImport("m", "toLower", 1, &imports);
  AppendSection(kSectionImport, imports, &mod);

  std::vector<uint8_t> funcs;
  EncodeU32Leb(1, &funcs);
  EncodeU32Leb(0, &funcs);
  AppendSection(kSectionFunction, funcs, &mod);

  std::vector<uint8_t> exports;
  EncodeU32Leb(1, &exports);
  EncodeExportEntry("run_sr", kExternalFunction, 2, &exports);
  AppendSection(kSectionExport, exports, &mod);

  std::vector<uint8_t> codes;
  EncodeU32Leb(1, &codes);
  std::vector<uint8_t> c;
  AppendLocalGet(0, &c);
  AppendCall(1, &c);
  AppendCall(0, &c);
  AppendEnd(&c);
  EncodeCodeEntry({}, c, &codes);
  AppendSection(kSectionCode, codes, &mod);
  return mod;
}

std::vector<uint8_t> BuildExtWellKnownImportsModule() {
  const ValueType externref = ValueType::AbstractRef(ValueTypeKind::kExternRef);
  const ValueType nn_externref =
      ValueType::AbstractRef(ValueTypeKind::kExternRef, false);
  const ValueType i32 = ValueType::I32();
  const ValueType i64 = ValueType::I64();
  const ValueType f32 = ValueType::F32();
  const ValueType f64 = ValueType::F64();

  enum TypeIdx : uint32_t {
    kTypeA16 = 0,
    kTypeAp = 1,
    kTypeFromCharCodeArray = 2,
    kTypeIntoCharCodeArray = 3,
    kTypeLength = 4,
    kTypeF64F64 = 5,
    kTypeDvGetI32 = 6,
    kTypeDvSet8 = 7,
    kTypeDvGetF32 = 8,
    kTypeDvSetF32 = 9,
    kTypeDvSetF64 = 10,
    kTypeDvGetI64 = 11,
    kTypeDvSetI64 = 12,
    kTypeRunExtWki = 13,
  };

  std::vector<uint8_t> mod = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};

  // Type section: 2 array types plus 12 function signatures.
  std::vector<uint8_t> types;
  EncodeU32Leb(14, &types);
  AppendBytes(std::array<uint8_t, 3>{kTypeCodeArray, 0x77, 0x01}, &types);
  AppendBytes(std::array<uint8_t, 3>{kTypeCodeArray, 0x6f, 0x01}, &types);
  const ValueType ref_a16 = ValueType::IndexedRef(kTypeA16, true);
  const ValueType ref_ap = ValueType::IndexedRef(kTypeAp, true);
  EncodeFuncSig(std::array<ValueType, 3>{ref_a16, i32, i32},
                std::array<ValueType, 1>{nn_externref}, &types);  // T2
  EncodeFuncSig(std::array<ValueType, 3>{externref, ref_a16, i32},
                std::array<ValueType, 1>{i32}, &types);  // T3
  EncodeFuncSig(std::array<ValueType, 1>{externref},
                std::array<ValueType, 1>{i32}, &types);  // T4
  EncodeFuncSig(std::array<ValueType, 1>{f64}, std::array<ValueType, 1>{f64},
                &types);  // T5
  EncodeFuncSig(std::array<ValueType, 3>{externref, i32, i32},
                std::array<ValueType, 1>{i32}, &types);  // T6
  EncodeFuncSig(std::array<ValueType, 3>{externref, i32, i32}, {},
                &types);  // T7
  EncodeFuncSig(std::array<ValueType, 3>{externref, i32, i32},
                std::array<ValueType, 1>{f32}, &types);  // T8
  EncodeFuncSig(std::array<ValueType, 4>{externref, i32, f32, i32}, {},
                &types);  // T9
  EncodeFuncSig(std::array<ValueType, 4>{externref, i32, f64, i32}, {},
                &types);  // T10
  EncodeFuncSig(std::array<ValueType, 3>{externref, i32, i32},
                std::array<ValueType, 1>{i64}, &types);  // T11
  EncodeFuncSig(std::array<ValueType, 4>{externref, i32, i64, i32}, {},
                &types);  // T12
  EncodeFuncSig(std::array<ValueType, 3>{externref, externref, f64},
                std::array<ValueType, 1>{f64}, &types);  // T13
  AppendSection(kSectionType, types, &mod);

  // Import section: 15 WKI and js-string functions (#0..#14).
  std::vector<uint8_t> imports;
  EncodeU32Leb(15, &imports);
  EncodeFuncImport("wasm:js-string", "fromCharCodeArray",
                   kTypeFromCharCodeArray, &imports);  // f0
  EncodeFuncImport("wasm:js-string", "intoCharCodeArray",
                   kTypeIntoCharCodeArray, &imports);                   // f1
  EncodeFuncImport("wasm:js-string", "length", kTypeLength, &imports);  // f2
  EncodeFuncImport("m", "acos", kTypeF64F64, &imports);                 // f3
  EncodeFuncImport("m", "asin", kTypeF64F64, &imports);                 // f4
  EncodeFuncImport("m", "atan", kTypeF64F64, &imports);                 // f5
  EncodeFuncImport("m", "tan", kTypeF64F64, &imports);                  // f6
  EncodeFuncImport("m", "exp", kTypeF64F64, &imports);                  // f7
  EncodeFuncImport("m", "dvGetUint16", kTypeDvGetI32, &imports);        // f8
  EncodeFuncImport("m", "dvSetUint8", kTypeDvSet8, &imports);           // f9
  EncodeFuncImport("m", "dvGetFloat32", kTypeDvGetF32, &imports);       // f10
  EncodeFuncImport("m", "dvSetFloat32", kTypeDvSetF32, &imports);       // f11
  EncodeFuncImport("m", "dvSetFloat64", kTypeDvSetF64, &imports);       // f12
  EncodeFuncImport("m", "dvGetBigInt64", kTypeDvGetI64, &imports);      // f13
  EncodeFuncImport("m", "dvSetBigInt64", kTypeDvSetI64, &imports);      // f14
  AppendSection(kSectionImport, imports, &mod);

  // Function section: f15 `run_ext_wki`.
  std::vector<uint8_t> funcs;
  EncodeU32Leb(1, &funcs);
  EncodeU32Leb(kTypeRunExtWki, &funcs);
  AppendSection(kSectionFunction, funcs, &mod);

  // Export section.
  std::vector<uint8_t> exports;
  EncodeU32Leb(1, &exports);
  EncodeExportEntry("run_ext_wki", kExternalFunction, 15, &exports);
  AppendSection(kSectionExport, exports, &mod);

  // Element section: passive externref segment for array.new_elem/init_elem.
  std::vector<uint8_t> elems;
  EncodeU32Leb(1, &elems);
  elems.push_back(0x05);  // passive segment with init expressions
  elems.push_back(0x6f);  // externref
  EncodeU32Leb(2, &elems);
  for (int i = 0; i < 2; ++i) {
    AppendOp(kOpRefNull, &elems);
    elems.push_back(0x6f);
    AppendEnd(&elems);
  }
  AppendSection(kSectionElement, elems, &mod);

  // Code section: f15 `run_ext_wki(dv, s, x) -> f64`.
  std::vector<uint8_t> codes;
  EncodeU32Leb(1, &codes);
  {
    std::vector<uint8_t> c;
    AppendF64Const(0.5, &c);
    AppendCall(3, &c);  // acos
    AppendF64Const(0.5, &c);
    AppendCall(4, &c);  // asin
    AppendOp(kOpF64Add, &c);
    AppendLocalGet(2, &c);
    AppendCall(5, &c);  // atan
    AppendOp(kOpF64Add, &c);
    AppendF64Const(0.5, &c);
    AppendCall(6, &c);  // tan
    AppendOp(kOpF64Add, &c);
    AppendF64Const(0.5, &c);
    AppendCall(7, &c);  // exp
    AppendOp(kOpF64Add, &c);

    // DataView WKIs on a 16-byte buffer.
    AppendLocalGet(0, &c);
    AppendI32Const(0, &c);
    AppendI32Const(42, &c);
    AppendCall(9, &c);  // dvSetUint8
    AppendLocalGet(0, &c);
    AppendI32Const(0, &c);
    AppendI32Const(1, &c);
    AppendCall(8, &c);  // dvGetUint16
    AppendOp(kOpF64SConvertI32, &c);
    AppendOp(kOpF64Add, &c);
    AppendLocalGet(0, &c);
    AppendI32Const(4, &c);
    AppendF32Const(1.5f, &c);
    AppendI32Const(1, &c);
    AppendCall(11, &c);  // dvSetFloat32
    AppendLocalGet(0, &c);
    AppendI32Const(4, &c);
    AppendI32Const(1, &c);
    AppendCall(10, &c);  // dvGetFloat32
    AppendOp(kOpF64ConvertF32, &c);
    AppendOp(kOpF64Add, &c);
    AppendLocalGet(0, &c);
    AppendI32Const(8, &c);
    AppendLocalGet(2, &c);
    AppendI32Const(1, &c);
    AppendCall(12, &c);  // dvSetFloat64
    AppendLocalGet(0, &c);
    AppendI32Const(8, &c);
    AppendI64Const(9, &c);
    AppendI32Const(1, &c);
    AppendCall(14, &c);  // dvSetBigInt64
    AppendLocalGet(0, &c);
    AppendI32Const(8, &c);
    AppendI32Const(1, &c);
    AppendCall(13, &c);  // dvGetBigInt64
    AppendOp(kOpF64SConvertI64, &c);
    AppendOp(kOpF64Add, &c);

    // js-string intoCharCodeArray + fromCharCodeArray.
    AppendI32Const(8, &c);
    AppendOp(kOpArrayNewDefault, &c);
    EncodeU32Leb(kTypeA16, &c);
    AppendOp(kOpLocalSet, &c);
    EncodeU32Leb(3, &c);
    AppendLocalGet(1, &c);
    AppendLocalGet(3, &c);
    AppendI32Const(0, &c);
    AppendCall(1, &c);  // intoCharCodeArray
    AppendOp(kOpDrop, &c);
    AppendLocalGet(3, &c);
    AppendI32Const(0, &c);
    AppendI32Const(4, &c);
    AppendCall(0, &c);  // fromCharCodeArray
    AppendCall(2, &c);  // length
    AppendOp(kOpF64SConvertI32, &c);
    AppendOp(kOpF64Add, &c);

    // Reference array.new_elem + array.init_elem.
    AppendI32Const(0, &c);
    AppendI32Const(2, &c);
    AppendOp(kOpArrayNewElem, &c);
    EncodeU32Leb(kTypeAp, &c);
    EncodeU32Leb(0, &c);
    AppendOp(kOpLocalTee, &c);
    EncodeU32Leb(4, &c);
    AppendI32Const(0, &c);
    AppendI32Const(0, &c);
    AppendI32Const(2, &c);
    AppendOp(kOpArrayInitElem, &c);
    EncodeU32Leb(kTypeAp, &c);
    EncodeU32Leb(0, &c);
    AppendLocalGet(4, &c);
    AppendOp(kOpArrayLen, &c);
    AppendOp(kOpF64SConvertI32, &c);
    AppendOp(kOpF64Add, &c);
    AppendEnd(&c);
    EncodeCodeEntry(std::array<ValueType, 2>{ref_a16, ref_ap}, c, &codes);
  }
  AppendSection(kSectionCode, codes, &mod);

  return mod;
}

std::vector<uint8_t> BuildJsPrototypesModule() {
  const ValueType externref = ValueType::AbstractRef(ValueTypeKind::kExternRef);

  enum TypeIdx : uint32_t {
    kTypeAp = 0,
    kTypeAf = 1,
    kTypeAd = 2,
    kTypeConfigureAll = 3,
    kTypeExtToExt = 4,
    kTypeVoidToExt = 5,
    kTypeExtExtToVoid = 6,
  };

  std::vector<uint8_t> mod = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};

  // Type section: 3 array types plus 4 function signatures.
  std::vector<uint8_t> types;
  EncodeU32Leb(7, &types);
  AppendBytes(std::array<uint8_t, 3>{kTypeCodeArray, 0x6f, 0x01}, &types);
  AppendBytes(std::array<uint8_t, 3>{kTypeCodeArray, 0x70, 0x01}, &types);
  AppendBytes(std::array<uint8_t, 3>{kTypeCodeArray, 0x78, 0x01}, &types);
  const ValueType ref_ap = ValueType::IndexedRef(kTypeAp, true);
  const ValueType ref_af = ValueType::IndexedRef(kTypeAf, true);
  const ValueType ref_ad = ValueType::IndexedRef(kTypeAd, true);
  EncodeFuncSig(std::array<ValueType, 4>{ref_ap, ref_af, ref_ad, externref}, {},
                &types);  // T3
  EncodeFuncSig(std::array<ValueType, 1>{externref},
                std::array<ValueType, 1>{externref}, &types);      // T4
  EncodeFuncSig({}, std::array<ValueType, 1>{externref}, &types);  // T5
  EncodeFuncSig(std::array<ValueType, 2>{externref, externref}, {},
                &types);  // T6
  AppendSection(kSectionType, types, &mod);

  // Import section: configureAll (#0) plus 2 prototype globals (#0..#1).
  std::vector<uint8_t> imports;
  EncodeU32Leb(3, &imports);
  EncodeFuncImport("wasm:js-prototypes", "configureAll", kTypeConfigureAll,
                   &imports);                                 // f0
  EncodeGlobalImport("p", "p0", externref, false, &imports);  // g0
  EncodeGlobalImport("p", "p1", externref, false, &imports);  // g1
  AppendSection(kSectionImport, imports, &mod);

  // Function section: f1..f6 callbacks, f7 `setup`.
  std::vector<uint8_t> funcs;
  EncodeU32Leb(7, &funcs);
  EncodeU32Leb(kTypeExtToExt, &funcs);      // f1: ctor
  EncodeU32Leb(kTypeVoidToExt, &funcs);     // f2: stat
  EncodeU32Leb(kTypeExtToExt, &funcs);      // f3: meth
  EncodeU32Leb(kTypeExtToExt, &funcs);      // f4: getter
  EncodeU32Leb(kTypeExtExtToVoid, &funcs);  // f5: setter
  EncodeU32Leb(kTypeExtToExt, &funcs);      // f6: sub
  EncodeU32Leb(kTypeExtToExt, &funcs);      // f7: setup
  AppendSection(kSectionFunction, funcs, &mod);

  // Export section.
  std::vector<uint8_t> exports;
  EncodeU32Leb(1, &exports);
  EncodeExportEntry("setup", kExternalFunction, 7, &exports);
  AppendSection(kSectionExport, exports, &mod);

  // Element section: passive externref prototypes seg 0 + funcref seg 1.
  std::vector<uint8_t> elems;
  EncodeU32Leb(2, &elems);
  elems.push_back(0x05);  // passive segment with init expressions
  elems.push_back(0x6f);  // externref
  EncodeU32Leb(2, &elems);
  AppendOp(kOpGlobalGet, &elems);
  EncodeU32Leb(0, &elems);
  AppendEnd(&elems);
  AppendOp(kOpGlobalGet, &elems);
  EncodeU32Leb(1, &elems);
  AppendEnd(&elems);
  elems.push_back(0x01);  // passive segment with function indices
  elems.push_back(0x00);
  EncodeU32Leb(6, &elems);
  for (uint32_t fi = 1; fi < 7; ++fi) {
    EncodeU32Leb(fi, &elems);
  }
  AppendSection(kSectionElement, elems, &mod);

  // DataCount section precedes Code section when passive data segments exist.
  std::vector<uint8_t> dc;
  EncodeU32Leb(1, &dc);
  AppendSection(kSectionDataCount, dc, &mod);

  // Prototypes descriptor for section-based configureAll (f7 first call).
  std::vector<uint8_t> proto_desc;
  EncodeU32Leb(2, &proto_desc);  // 2 prototypes: p0, p1
  // Prototype 0: parent -1, constructor "P0", static "stat", methods m/acc.
  EncodeI32Leb(-1, &proto_desc);
  EncodeU32Leb(1, &proto_desc);
  EncodeUtf8Name("P0", &proto_desc);
  EncodeU32Leb(1, &proto_desc);
  proto_desc.push_back(0x00);  // static method
  EncodeUtf8Name("stat", &proto_desc);
  EncodeU32Leb(3, &proto_desc);
  proto_desc.push_back(0x00);  // method
  EncodeUtf8Name("m", &proto_desc);
  proto_desc.push_back(0x01);  // getter
  EncodeUtf8Name("acc", &proto_desc);
  proto_desc.push_back(0x02);  // setter (updates AccessorPair in place)
  EncodeUtf8Name("acc", &proto_desc);
  // Prototype 1: parent 0 (p0), no constructor, method "sub".
  EncodeI32Leb(0, &proto_desc);
  EncodeU32Leb(0, &proto_desc);
  EncodeU32Leb(1, &proto_desc);
  proto_desc.push_back(0x00);
  EncodeUtf8Name("sub", &proto_desc);

  // Code section.
  std::vector<uint8_t> codes;
  EncodeU32Leb(7, &codes);
  // f1, f3, f4, f6: return arg 0.
  auto encode_identity_ext = [&]() {
    std::vector<uint8_t> c;
    AppendLocalGet(0, &c);
    AppendEnd(&c);
    EncodeCodeEntry({}, c, &codes);
  };
  // f1 (ctor).
  encode_identity_ext();
  // f2 (stat).
  {
    std::vector<uint8_t> c;
    AppendOp(kOpRefNull, &c);
    c.push_back(0x6f);
    AppendEnd(&c);
    EncodeCodeEntry({}, c, &codes);
  }
  // f3 (meth), f4 (getter).
  encode_identity_ext();
  encode_identity_ext();
  // f5 (setter).
  {
    std::vector<uint8_t> c;
    AppendEnd(&c);
    EncodeCodeEntry({}, c, &codes);
  }
  // f6 (sub).
  encode_identity_ext();

  // f7: setup(cons) invokes both section-based and array-based configureAll.
  {
    std::vector<uint8_t> c;
    AppendI32Const(0, &c);
    AppendI32Const(2, &c);
    AppendOp(kOpArrayNewElem, &c);
    EncodeU32Leb(kTypeAp, &c);
    EncodeU32Leb(0, &c);
    AppendI32Const(0, &c);
    AppendI32Const(6, &c);
    AppendOp(kOpArrayNewElem, &c);
    EncodeU32Leb(kTypeAf, &c);
    EncodeU32Leb(1, &c);
    AppendI32Const(0, &c);
    AppendI32Const(static_cast<int32_t>(proto_desc.size()), &c);
    AppendOp(kOpArrayNewData, &c);
    EncodeU32Leb(kTypeAd, &c);
    EncodeU32Leb(0, &c);
    AppendLocalGet(0, &c);
    AppendCall(0, &c);

    // Second call uses array.new_fixed to exercise non-section setup.
    static constexpr std::array<uint8_t, 7> kExtraDesc = {
        0x01, 0x7f, 0x00, 0x01, 0x00, 0x01, 0x78,
    };
    AppendOp(kOpGlobalGet, &c);
    EncodeU32Leb(1, &c);
    AppendOp(kOpArrayNewFixed, &c);
    EncodeU32Leb(kTypeAp, &c);
    EncodeU32Leb(1, &c);
    AppendOp(kOpRefFunc, &c);
    EncodeU32Leb(3, &c);
    AppendOp(kOpArrayNewFixed, &c);
    EncodeU32Leb(kTypeAf, &c);
    EncodeU32Leb(1, &c);
    for (uint8_t b : kExtraDesc) {
      AppendI32Const(b, &c);
    }
    AppendOp(kOpArrayNewFixed, &c);
    EncodeU32Leb(kTypeAd, &c);
    EncodeU32Leb(static_cast<uint32_t>(kExtraDesc.size()), &c);
    AppendLocalGet(0, &c);
    AppendCall(0, &c);

    AppendLocalGet(0, &c);
    AppendEnd(&c);
    EncodeCodeEntry({}, c, &codes);
  }
  AppendSection(kSectionCode, codes, &mod);

  // Passive data section with prototype descriptor bytes.
  std::vector<uint8_t> data_sec;
  EncodeU32Leb(1, &data_sec);
  data_sec.push_back(0x01);  // passive
  EncodeU32Leb(static_cast<uint32_t>(proto_desc.size()), &data_sec);
  AppendBytes(proto_desc, &data_sec);
  AppendSection(kSectionData, data_sec, &mod);

  return mod;
}

}  // namespace wasm
}  // namespace redline
