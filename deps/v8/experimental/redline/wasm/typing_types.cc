// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/typing_internal.h"
#include "experimental/redline/wasm/typing_v8_internal.h"
#include "src/base/vector.h"
#include "src/wasm/decoder.h"
#include "src/wasm/function-body-decoder-impl.h"
#include "src/wasm/struct-types.h"
#include "src/wasm/value-type.h"
#include "src/wasm/wasm-constants.h"
#include "src/wasm/wasm-features.h"
#include "src/wasm/wasm-module.h"
#include "src/wasm/wasm-opcodes-inl.h"
#include "src/wasm/wasm-opcodes.h"

namespace redline {
namespace wasm {

namespace {

namespace iw = v8::internal::wasm;

const char* AbstractHeapTypeName(ValueTypeKind kind) {
  switch (kind) {
    case ValueTypeKind::kFuncRef:
      return "func";
    case ValueTypeKind::kExternRef:
      return "extern";
    case ValueTypeKind::kAnyRef:
      return "any";
    case ValueTypeKind::kEqRef:
      return "eq";
    case ValueTypeKind::kI31Ref:
      return "i31";
    case ValueTypeKind::kStructRef:
      return "struct";
    case ValueTypeKind::kArrayRef:
      return "array";
    case ValueTypeKind::kExnRef:
      return "exn";
    case ValueTypeKind::kContRef:
      return "cont";
    case ValueTypeKind::kWaitqueueRef:
      return "waitqueue";
    case ValueTypeKind::kNoneRef:
      return "none";
    case ValueTypeKind::kNoFuncRef:
      return "nofunc";
    case ValueTypeKind::kNoExternRef:
      return "noextern";
    case ValueTypeKind::kNoExnRef:
      return "noexn";
    case ValueTypeKind::kNoContRef:
      return "nocont";
    case ValueTypeKind::kNoWaitqueueRef:
      return "nowaitqueue";
    case ValueTypeKind::kStringRef:
      return "string";
    case ValueTypeKind::kStringViewWtf8:
      return "stringview_wtf8";
    case ValueTypeKind::kStringViewWtf16:
      return "stringview_wtf16";
    case ValueTypeKind::kStringViewIter:
      return "stringview_iter";
    case ValueTypeKind::kExternString:
      return "<extern_string>";
    default:
      return "<unknown>";
  }
}

const char* NullableNullShorthand(ValueTypeKind kind) {
  switch (kind) {
    case ValueTypeKind::kNoneRef:
      return "nullref";
    case ValueTypeKind::kNoFuncRef:
      return "nullfuncref";
    case ValueTypeKind::kNoExternRef:
      return "nullexternref";
    case ValueTypeKind::kNoExnRef:
      return "nullexnref";
    case ValueTypeKind::kNoContRef:
      return "nullcontref";
    default:
      return nullptr;
  }
}

bool IsStringViewKind(ValueTypeKind kind) {
  return kind == ValueTypeKind::kStringViewWtf8 ||
         kind == ValueTypeKind::kStringViewWtf16 ||
         kind == ValueTypeKind::kStringViewIter;
}

bool SkipTypeSectionValueType(iw::Decoder* dec, iw::WasmEnabledFeatures enabled,
                              iw::WasmDetectedFeatures* detected) {
  if (!dec->ok() || !dec->more()) {
    return false;
  }
  const auto [vt, len] =
      iw::value_type_reader::read_value_type<iw::Decoder::NoValidationTag>(
          dec, dec->pc(), enabled, detected);
  (void)vt;
  if (len == 0) {
    return false;
  }
  dec->consume_bytes(len, "type section value type");
  return dec->ok();
}

bool SkipTypeSectionStorageType(iw::Decoder* dec,
                                iw::WasmEnabledFeatures enabled,
                                iw::WasmDetectedFeatures* detected) {
  if (!dec->ok() || !dec->more()) {
    return false;
  }
  const uint8_t b = dec->read_u8<iw::Decoder::NoValidationTag>(
      dec->pc(), "storage type code");
  if (!dec->ok()) {
    return false;
  }
  if (b == iw::kI8Code || b == iw::kI16Code || b == iw::kF16Code) {
    dec->consume_bytes(1, "packed storage type");
    return dec->ok();
  }
  return SkipTypeSectionValueType(dec, enabled, detected);
}

bool SkipTypeSectionSubtype(iw::Decoder* dec, iw::WasmEnabledFeatures enabled,
                            iw::WasmDetectedFeatures* detected,
                            detail::DecodedTypeHeader* out_header,
                            std::string* error) {
  auto fail = [&](std::string msg) {
    if (error != nullptr) {
      *error = std::move(msg);
    }
    return false;
  };
  if (!dec->ok() || !dec->more()) {
    return fail("unexpected end of Type section subtype");
  }
  detail::DecodedTypeHeader hdr;
  uint8_t kind =
      dec->read_u8<iw::Decoder::NoValidationTag>(dec->pc(), "subtype kind");
  if (!dec->ok()) {
    return fail("failed reading Type section subtype kind");
  }
  if (kind == iw::kWasmSubtypeCode || kind == iw::kWasmSubtypeFinalCode) {
    hdr.is_final = (kind == iw::kWasmSubtypeFinalCode);
    dec->consume_bytes(1, "sub");
    const uint32_t sup_count = dec->consume_u32v("supertype count");
    if (!dec->ok() || sup_count > 1) {
      return fail(StringPrintf("invalid supertype count %u", sup_count));
    }
    if (sup_count == 1) {
      hdr.supertype = dec->consume_u32v("supertype");
    }
    if (!dec->ok() || !dec->more()) {
      return fail("truncated subtype header");
    }
    kind = dec->read_u8<iw::Decoder::NoValidationTag>(dec->pc(), "shared kind");
  }
  if (dec->ok() && kind == iw::kSharedFlagCode) {
    hdr.is_shared = true;
    dec->consume_bytes(1, "shared");
    if (!dec->ok() || !dec->more()) {
      return fail("truncated shared type header");
    }
    kind =
        dec->read_u8<iw::Decoder::NoValidationTag>(dec->pc(), "describes kind");
  }
  if (dec->ok() && kind == iw::kWasmDescribesCode) {
    hdr.is_descriptor = true;
    dec->consume_bytes(1, "describes");
    hdr.describes_index = dec->consume_u32v("describes index");
    if (!dec->ok() || !dec->more()) {
      return fail("truncated describes type header");
    }
    kind = dec->read_u8<iw::Decoder::NoValidationTag>(dec->pc(),
                                                      "descriptor kind");
  }
  if (dec->ok() && kind == iw::kWasmDescriptorCode) {
    hdr.has_descriptor = true;
    dec->consume_bytes(1, "descriptor");
    hdr.descriptor_index = dec->consume_u32v("descriptor index");
    if (!dec->ok() || !dec->more()) {
      return fail("truncated descriptor type header");
    }
  }
  if (!dec->ok() || !dec->more()) {
    return fail("missing base type kind");
  }
  const uint8_t base = dec->consume_u8("base type kind");
  if (!dec->ok()) {
    return fail("failed reading base type kind");
  }
  if ((hdr.has_descriptor || hdr.is_descriptor) &&
      base != iw::kWasmStructTypeCode) {
    return fail("descriptor clauses require a struct type");
  }
  switch (base) {
    case iw::kWasmFunctionTypeCode: {
      hdr.kind = TypeDefKind::kFunction;
      const uint32_t np = dec->consume_u32v("param count");
      for (uint32_t i = 0; dec->ok() && i < np; ++i) {
        if (!SkipTypeSectionValueType(dec, enabled, detected)) {
          return fail("invalid function parameter type");
        }
      }
      const uint32_t nr = dec->consume_u32v("result count");
      for (uint32_t i = 0; dec->ok() && i < nr; ++i) {
        if (!SkipTypeSectionValueType(dec, enabled, detected)) {
          return fail("invalid function result type");
        }
      }
      if (!dec->ok()) {
        return fail("truncated function type");
      }
      hdr.param_or_field_count = np;
      hdr.result_count = nr;
      break;
    }
    case iw::kWasmStructTypeCode: {
      hdr.kind = TypeDefKind::kStruct;
      const uint32_t nf = dec->consume_u32v("field count");
      for (uint32_t i = 0; dec->ok() && i < nf; ++i) {
        if (!SkipTypeSectionStorageType(dec, enabled, detected)) {
          return fail("invalid struct field type");
        }
        const uint8_t mut = dec->consume_u8("field mut");
        if (!dec->ok() || mut > 1) {
          return fail("invalid struct field mutability");
        }
      }
      if (!dec->ok()) {
        return fail("truncated struct type");
      }
      hdr.param_or_field_count = nf;
      break;
    }
    case iw::kWasmArrayTypeCode: {
      hdr.kind = TypeDefKind::kArray;
      if (!SkipTypeSectionStorageType(dec, enabled, detected)) {
        return fail("invalid array element type");
      }
      const uint8_t mut = dec->consume_u8("array mut");
      if (!dec->ok() || mut > 1) {
        return fail("invalid array element mutability");
      }
      break;
    }
    case iw::kWasmContTypeCode: {
      hdr.kind = TypeDefKind::kCont;
      if (!dec->more()) {
        return fail("truncated continuation type");
      }
      const auto [ht, len] =
          iw::value_type_reader::read_heap_type<iw::Decoder::NoValidationTag>(
              dec, dec->pc(), enabled, detected);
      if (len == 0 || !ht.has_index() || ht.is_exact()) {
        return fail("invalid continuation signature heap type");
      }
      dec->consume_bytes(len, "cont heap type");
      if (!dec->ok()) {
        return fail("truncated continuation heap type");
      }
      hdr.cont_sig_index = ht.ref_index().index;
      break;
    }
    default:
      return fail(StringPrintf("unknown base type code 0x%02x", base));
  }
  if (out_header != nullptr) {
    *out_header = hdr;
  }
  return true;
}

bool ParseTypeSectionBody(std::span<const uint8_t> payload,
                          uint32_t expected_num_types,
                          std::vector<RecGroupInfo>* out_groups,
                          std::vector<detail::DecodedTypeHeader>* out_headers,
                          std::string* error) {
  auto fail = [&](std::string msg) {
    if (out_groups != nullptr) {
      out_groups->clear();
    }
    if (out_headers != nullptr) {
      out_headers->clear();
    }
    if (error != nullptr) {
      *error = std::move(msg);
    }
    return false;
  };
  if (out_groups != nullptr) {
    out_groups->clear();
  }
  if (out_headers != nullptr) {
    out_headers->clear();
  }
  iw::Decoder dec(payload.data(), payload.data() + payload.size());
  const iw::WasmEnabledFeatures enabled = iw::WasmEnabledFeatures::All();
  iw::WasmDetectedFeatures detected;

  const uint32_t entries = dec.consume_u32v("types count");
  if (!dec.ok() || entries > dec.available_bytes()) {
    return fail("truncated Type section count");
  }
  if (out_headers != nullptr) {
    out_headers->reserve(expected_num_types);
  }
  uint32_t next_ti = 0;
  for (uint32_t e = 0; dec.ok() && e < entries; ++e) {
    if (!dec.more()) {
      return fail("unexpected end of Type section entry");
    }
    const uint8_t kind =
        dec.read_u8<iw::Decoder::NoValidationTag>(dec.pc(), "entry kind");
    if (!dec.ok()) {
      return fail("failed reading Type section entry kind");
    }
    bool explicit_rec = false;
    uint32_t group_size = 1;
    if (kind == iw::kWasmRecursiveTypeGroupCode) {
      explicit_rec = true;
      dec.consume_bytes(1, "rec group");
      group_size = dec.consume_u32v("rec group size");
    }
    if (!dec.ok() || group_size > dec.available_bytes() ||
        group_size > expected_num_types - next_ti) {
      return fail("rec group extends beyond module type count");
    }
    for (uint32_t j = 0; j < group_size; ++j) {
      detail::DecodedTypeHeader hdr;
      std::string sub_err;
      if (!SkipTypeSectionSubtype(&dec, enabled, &detected,
                                  out_headers != nullptr ? &hdr : nullptr,
                                  &sub_err)) {
        return fail(StringPrintf("type #%u at +0x%x: %s", next_ti + j,
                                 dec.pc_offset(), sub_err.c_str()));
      }
      if (out_headers != nullptr) {
        out_headers->push_back(hdr);
      }
    }
    if (out_groups != nullptr) {
      out_groups->push_back(RecGroupInfo{next_ti, group_size, explicit_rec});
    }
    next_ti += group_size;
  }
  if (!dec.ok() || dec.more() || next_ti != expected_num_types) {
    return fail(StringPrintf("Type section mismatch: parsed %u/%u types",
                             next_ti, expected_num_types));
  }
  return true;
}

}  // namespace

namespace detail {

bool VerifyRecGroupsMatchV8Module(
    const iw::WasmModule& v8_module,
    const std::vector<detail::DecodedTypeHeader>& headers, std::string* error) {
  auto fail = [&](std::string msg) {
    if (error != nullptr) {
      *error = std::move(msg);
    }
    return false;
  };
  if (headers.size() != v8_module.types.size()) {
    return fail(StringPrintf("header count %zu != V8 type count %zu",
                             headers.size(), v8_module.types.size()));
  }
  for (uint32_t ti = 0; ti < v8_module.types.size(); ++ti) {
    const iw::TypeDefinition& td = v8_module.types[ti];
    const detail::DecodedTypeHeader& h = headers[ti];
    const uint32_t expected_super =
        td.supertype.valid() ? td.supertype.index : TypeDefInfo::kNoSupertype;
    if (h.is_final != td.is_final ||
        h.is_shared != static_cast<bool>(td.is_shared) ||
        h.supertype != expected_super ||
        h.has_descriptor != td.has_descriptor() ||
        h.is_descriptor != td.is_descriptor()) {
      return fail(StringPrintf("metadata mismatch on type #%u", ti));
    }
    if (h.has_descriptor && h.descriptor_index != td.descriptor.index) {
      return fail(StringPrintf("descriptor index mismatch on type #%u", ti));
    }
    if (h.is_descriptor && h.describes_index != td.describes.index) {
      return fail(StringPrintf("describes index mismatch on type #%u", ti));
    }
    switch (td.kind) {
      case iw::TypeDefinition::kFunction:
        if (h.kind != TypeDefKind::kFunction || td.function_sig == nullptr ||
            h.param_or_field_count != td.function_sig->parameter_count() ||
            h.result_count != td.function_sig->return_count()) {
          return fail(StringPrintf("function sig mismatch on type #%u", ti));
        }
        break;
      case iw::TypeDefinition::kStruct:
        if (h.kind != TypeDefKind::kStruct || td.struct_type == nullptr ||
            h.param_or_field_count != td.struct_type->field_count()) {
          return fail(
              StringPrintf("struct field count mismatch on type #%u", ti));
        }
        break;
      case iw::TypeDefinition::kArray:
        if (h.kind != TypeDefKind::kArray || td.array_type == nullptr) {
          return fail(StringPrintf("array type mismatch on type #%u", ti));
        }
        break;
      case iw::TypeDefinition::kCont:
        if (h.kind != TypeDefKind::kCont || td.cont_type == nullptr ||
            h.cont_sig_index != td.cont_type->contfun_typeindex().index) {
          return fail(StringPrintf("cont type mismatch on type #%u", ti));
        }
        break;
    }
  }
  return true;
}

bool ScanTypeSectionRecGroups(std::span<const uint8_t> wire_bytes,
                              const std::vector<SectionInfo>& sections,
                              uint32_t num_types,
                              std::vector<RecGroupInfo>* out_groups,
                              std::vector<DecodedTypeHeader>* out_headers,
                              std::string* error) {
  auto fail = [&](std::string msg) {
    if (out_groups != nullptr) {
      out_groups->clear();
    }
    if (out_headers != nullptr) {
      out_headers->clear();
    }
    if (error != nullptr) {
      *error = std::move(msg);
    }
    return false;
  };
  if (out_groups == nullptr) {
    return fail("null out_groups pointer");
  }
  out_groups->clear();
  if (out_headers != nullptr) {
    out_headers->clear();
  }
  const SectionInfo* type_sec = nullptr;
  for (const SectionInfo& sec : sections) {
    if (sec.id == static_cast<uint8_t>(iw::kTypeSectionCode)) {
      type_sec = &sec;
      break;
    }
  }
  if (type_sec == nullptr) {
    if (num_types == 0) {
      return true;
    }
    return fail("missing Type section for non-empty types");
  }
  if (type_sec->payload_offset > wire_bytes.size() ||
      type_sec->payload_size > wire_bytes.size() - type_sec->payload_offset) {
    return fail("Type section bounds exceed wire bytes");
  }
  return ParseTypeSectionBody(
      wire_bytes.subspan(type_sec->payload_offset, type_sec->payload_size),
      num_types, out_groups, out_headers, error);
}

}  // namespace detail

std::string ValueType::ToString() const {
  switch (kind) {
    case ValueTypeKind::kVoid:
      return "<void>";
    case ValueTypeKind::kI32:
      return "i32";
    case ValueTypeKind::kI64:
      return "i64";
    case ValueTypeKind::kF32:
      return "f32";
    case ValueTypeKind::kF64:
      return "f64";
    case ValueTypeKind::kV128:
      return "v128";
    case ValueTypeKind::kI8:
      return "i8";
    case ValueTypeKind::kI16:
      return "i16";
    case ValueTypeKind::kF16:
      return "f16";
    case ValueTypeKind::kTop:
      return "<top>";
    case ValueTypeKind::kBottom:
      return "<bot>";
    case ValueTypeKind::kIndexedRef: {
      std::string out = "(ref ";
      if (nullable) {
        out += "null ";
      }
      if (exact) {
        out += "exact ";
      }
      out += std::to_string(type_index);
      out += ')';
      return out;
    }
    default:
      break;
  }

  if (IsStringViewKind(kind)) {
    std::string out;
    if (shared) {
      out += "shared ";
    }
    out += AbstractHeapTypeName(kind);
    return out;
  }

  if (nullable) {
    if (const char* special = NullableNullShorthand(kind)) {
      if (shared) {
        return std::string("(shared ") + special + ")";
      }
      return special;
    }
    std::string out;
    if (shared) {
      out += "shared ";
    }
    out += AbstractHeapTypeName(kind);
    out += "ref";
    return out;
  }

  std::string out = "(ref ";
  if (shared) {
    out += "shared ";
  }
  out += AbstractHeapTypeName(kind);
  out += ')';
  return out;
}

namespace {

enum class RefHierarchy : uint8_t {
  kOther,
  kAny,
  kFunc,
  kExtern,
  kExn,
};

RefHierarchy ClassifyRefHierarchy(const ModuleAnalysis& analysis, ValueType t) {
  if (!t.IsRef() || t.shared) {
    return RefHierarchy::kOther;
  }
  if (t.IsIndexedRef()) {
    if (t.type_index >= analysis.types.size()) {
      return RefHierarchy::kOther;
    }
    const TypeDefInfo& td = analysis.types[t.type_index];
    if (td.is_shared) {
      return RefHierarchy::kOther;
    }
    switch (td.kind) {
      case TypeDefKind::kStruct:
      case TypeDefKind::kArray:
        return RefHierarchy::kAny;
      case TypeDefKind::kFunction:
        return RefHierarchy::kFunc;
      case TypeDefKind::kCont:
        return RefHierarchy::kOther;
    }
  }
  switch (t.kind) {
    case ValueTypeKind::kAnyRef:
    case ValueTypeKind::kEqRef:
    case ValueTypeKind::kI31Ref:
    case ValueTypeKind::kStructRef:
    case ValueTypeKind::kArrayRef:
    case ValueTypeKind::kNoneRef:
    case ValueTypeKind::kStringRef:
      return RefHierarchy::kAny;
    case ValueTypeKind::kFuncRef:
    case ValueTypeKind::kNoFuncRef:
      return RefHierarchy::kFunc;
    case ValueTypeKind::kExternRef:
    case ValueTypeKind::kNoExternRef:
    case ValueTypeKind::kExternString:
      return RefHierarchy::kExtern;
    case ValueTypeKind::kExnRef:
    case ValueTypeKind::kNoExnRef:
      return RefHierarchy::kExn;
    default:
      return RefHierarchy::kOther;
  }
}

}  // namespace

bool ModuleAnalysis::IsClassifiableRef(ValueType t) const {
  return !t.exact && ClassifyRefHierarchy(*this, t) != RefHierarchy::kOther;
}

bool ModuleAnalysis::SameRefHierarchy(ValueType a, ValueType b) const {
  const RefHierarchy ha = ClassifyRefHierarchy(*this, a);
  return ha != RefHierarchy::kOther && ha == ClassifyRefHierarchy(*this, b);
}

bool ModuleAnalysis::IsSubtypeOf(ValueType sub, ValueType sup) const {
  if (sub == sup) {
    return true;
  }
  if (!sub.IsRef() || !sup.IsRef() || sub.shared != sup.shared) {
    return false;
  }
  if (sub.nullable && !sup.nullable) {
    return false;
  }
  const RefHierarchy hsub = ClassifyRefHierarchy(*this, sub);
  const RefHierarchy hsup = ClassifyRefHierarchy(*this, sup);
  if (hsub == RefHierarchy::kOther || hsub != hsup) {
    return false;
  }
  // Bottom reference types are subtypes of every type in their hierarchy,
  // including nullable exact types.
  if (sub.kind == ValueTypeKind::kNoneRef ||
      sub.kind == ValueTypeKind::kNoFuncRef ||
      sub.kind == ValueTypeKind::kNoExternRef ||
      sub.kind == ValueTypeKind::kNoExnRef) {
    return true;
  }
  if (sup.exact) {
    if (!sub.exact || sub.kind != sup.kind) {
      return false;
    }
    if (sub.IsIndexedRef()) {
      return sub.type_index < types.size() && sup.type_index < types.size() &&
             types[sub.type_index].canonical_id ==
                 types[sup.type_index].canonical_id;
    }
    return sub.type_index == sup.type_index;
  }
  if (sub.IsIndexedRef()) {
    if (sup.IsIndexedRef()) {
      if (sub.type_index >= types.size() || sup.type_index >= types.size()) {
        return false;
      }
      const uint32_t sup_canon = types[sup.type_index].canonical_id;
      uint32_t cur = sub.type_index;
      for (size_t step = 0; step <= types.size() && cur < types.size();
           ++step) {
        if (types[cur].canonical_id == sup_canon) {
          return true;
        }
        cur = types[cur].supertype;
      }
      return false;
    }
    const TypeDefKind dk = types[sub.type_index].kind;
    if (dk == TypeDefKind::kStruct) {
      return sup.kind == ValueTypeKind::kStructRef ||
             sup.kind == ValueTypeKind::kEqRef ||
             sup.kind == ValueTypeKind::kAnyRef;
    }
    if (dk == TypeDefKind::kArray) {
      return sup.kind == ValueTypeKind::kArrayRef ||
             sup.kind == ValueTypeKind::kEqRef ||
             sup.kind == ValueTypeKind::kAnyRef;
    }
    if (dk == TypeDefKind::kFunction) {
      return sup.kind == ValueTypeKind::kFuncRef;
    }
    return false;
  }
  if (sup.IsIndexedRef()) {
    return false;
  }
  if (sub.kind == sup.kind) {
    return true;
  }
  switch (sub.kind) {
    case ValueTypeKind::kI31Ref:
    case ValueTypeKind::kStructRef:
    case ValueTypeKind::kArrayRef:
      return sup.kind == ValueTypeKind::kEqRef ||
             sup.kind == ValueTypeKind::kAnyRef;
    case ValueTypeKind::kEqRef:
    case ValueTypeKind::kStringRef:
      return sup.kind == ValueTypeKind::kAnyRef;
    case ValueTypeKind::kExternString:
      return sup.kind == ValueTypeKind::kExternRef;
    default:
      return false;
  }
}

}  // namespace wasm
}  // namespace redline
