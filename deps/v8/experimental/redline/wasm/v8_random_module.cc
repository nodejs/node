// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/wasm/v8_random_module.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#ifdef V8_WASM_RANDOM_FUZZERS
#include "experimental/redline/base/log.h"
#include "experimental/redline/wasm/v8_value_type.h"
#include "src/base/vector.h"
#include "src/wasm/fuzzing/random-module-generation.h"
#include "src/wasm/value-type.h"
#include "src/wasm/wasm-module.h"
#include "src/zone/accounting-allocator.h"
#include "src/zone/zone.h"
#endif

namespace redline {
namespace wasm {

#ifdef V8_WASM_RANDOM_FUZZERS

namespace {

namespace iw = v8::internal::wasm;
namespace iwf = v8::internal::wasm::fuzzing;

bool TryToV8ValueType(ValueType vt, iw::ValueType* out) {
  if (vt.shared || vt.exact) {
    return false;
  }
  const iw::Nullability nullability =
      vt.nullable ? iw::kNullable : iw::kNonNullable;
  switch (vt.kind) {
    case ValueTypeKind::kI32:
      *out = iw::kWasmI32;
      return true;
    case ValueTypeKind::kI64:
      *out = iw::kWasmI64;
      return true;
    case ValueTypeKind::kF32:
      *out = iw::kWasmF32;
      return true;
    case ValueTypeKind::kF64:
      *out = iw::kWasmF64;
      return true;
    case ValueTypeKind::kFuncRef:
      *out = iw::ValueType::RefMaybeNull(iw::kWasmFuncRef.heap_type(),
                                         nullability);
      return true;
    case ValueTypeKind::kExternRef:
      *out = iw::ValueType::RefMaybeNull(iw::kWasmExternRef.heap_type(),
                                         nullability);
      return true;
    case ValueTypeKind::kAnyRef:
      *out =
          iw::ValueType::RefMaybeNull(iw::kWasmAnyRef.heap_type(), nullability);
      return true;
    case ValueTypeKind::kEqRef:
      *out =
          iw::ValueType::RefMaybeNull(iw::kWasmEqRef.heap_type(), nullability);
      return true;
    case ValueTypeKind::kI31Ref:
      *out =
          iw::ValueType::RefMaybeNull(iw::kWasmI31Ref.heap_type(), nullability);
      return true;
    case ValueTypeKind::kStructRef:
      *out = iw::ValueType::RefMaybeNull(iw::kWasmStructRef.heap_type(),
                                         nullability);
      return true;
    case ValueTypeKind::kArrayRef:
      *out = iw::ValueType::RefMaybeNull(iw::kWasmArrayRef.heap_type(),
                                         nullability);
      return true;
    default:
      return false;
  }
}

FunctionSignature FromV8FunctionSig(const iw::FunctionSig* sig) {
  FunctionSignature out;
  if (sig == nullptr) {
    return out;
  }
  out.params.reserve(sig->parameter_count());
  for (iw::ValueType p : sig->parameters()) {
    out.params.push_back(ConvertV8ValueType(p));
  }
  out.results.reserve(sig->return_count());
  for (iw::ValueType r : sig->returns()) {
    out.results.push_back(ConvertV8ValueType(r));
  }
  return out;
}

bool TryToV8FunctionSig(v8::internal::Zone* zone, const FunctionSignature& sig,
                        const iw::FunctionSig** out) {
  iw::FunctionSig::Builder builder(zone, sig.results.size(), sig.params.size());
  for (const ValueType& r : sig.results) {
    iw::ValueType v8_type;
    if (!TryToV8ValueType(r, &v8_type)) {
      return false;
    }
    builder.AddReturn(v8_type);
  }
  for (const ValueType& p : sig.params) {
    iw::ValueType v8_type;
    if (!TryToV8ValueType(p, &v8_type)) {
      return false;
    }
    builder.AddParam(v8_type);
  }
  *out = builder.Get();
  return true;
}

iwf::WasmModuleGenerationOptions ToV8Options(V8GenOptions options) {
  switch (options) {
    case V8GenOptions::kMvp:
      return iwf::WasmModuleGenerationOptions::MVP();
    case V8GenOptions::kSimd:
      return iwf::WasmModuleGenerationOptions::Simd();
    case V8GenOptions::kWasmGc:
      return iwf::WasmModuleGenerationOptions::WasmGC();
    case V8GenOptions::kAll:
      return iwf::WasmModuleGenerationOptions::All();
  }
  Fatal("wasm: unexpected V8GenOptions %u", static_cast<unsigned>(options));
}

}  // namespace

bool HasV8RandomModuleGenerator() { return true; }

bool GenerateV8WasmModule(const V8GenRequest& request, V8GenModule* out) {
  if (out == nullptr) {
    return false;
  }
  *out = V8GenModule{};
  if (request.entry_point != V8GenEntryPoint::kRandom &&
      !request.imports.empty()) {
    return false;
  }
  out->entry_point = request.entry_point;
  out->options = request.options;

  static constexpr uint8_t kEmptyByte = 0;
  const uint8_t* data_ptr =
      request.data.empty() ? &kEmptyByte : request.data.data();
  const v8::base::Vector<const uint8_t> data(data_ptr, request.data.size());

  v8::internal::AccountingAllocator allocator;
  v8::internal::Zone zone(&allocator, "redline-v8-wasm-gen");
  v8::base::Vector<uint8_t> wire_bytes;

  switch (request.entry_point) {
    case V8GenEntryPoint::kRandom: {
      const iwf::WasmModuleGenerationOptions v8_opts =
          ToV8Options(request.options);
      std::vector<iwf::ExportData> v8_imports;
      v8_imports.reserve(request.imports.size());
      out->imports.reserve(request.imports.size());
      for (const FunctionPort& imp : request.imports) {
        const iw::FunctionSig* sig = nullptr;
        if (!TryToV8FunctionSig(&zone, imp.sig, &sig)) {
          *out = V8GenModule{};
          return false;
        }
        FunctionPort normalized = imp;
        if (normalized.module_name.empty()) {
          normalized.module_name = "m";
        }
        v8_imports.emplace_back(normalized.name, sig, normalized.module_name);
        out->imports.push_back(std::move(normalized));
      }
      std::vector<iwf::ExportData> v8_exports;
      wire_bytes = iwf::GenerateRandomWasmModule(&zone, v8_opts, data,
                                                 &v8_exports, &v8_imports);
      if (wire_bytes.empty()) {
        *out = V8GenModule{};
        return false;
      }
      out->uses_string_builtins = v8_opts.generate_wasm_gc();
      out->exports.reserve(v8_exports.size());
      for (const iwf::ExportData& exp : v8_exports) {
        out->exports.push_back(FunctionPort{exp.module_name, exp.name,
                                            FromV8FunctionSig(exp.sig)});
      }
      break;
    }
    case V8GenEntryPoint::kInitExpressions: {
      size_t count = 0;
      wire_bytes =
          iwf::GenerateWasmModuleForInitExpressions(&zone, data, &count);
      if (wire_bytes.empty()) {
        *out = V8GenModule{};
        return false;
      }
      out->uses_string_builtins = false;
      out->exported_globals.reserve(count);
      for (size_t i = 0; i < count; ++i) {
        out->exported_globals.push_back("g" + std::to_string(i));
      }
      break;
    }
    case V8GenEntryPoint::kDeopt: {
      wire_bytes = iwf::GenerateWasmModuleForDeopt(
          &zone, data, out->deopt_callees, out->deopt_inlinees);
      if (wire_bytes.empty()) {
        *out = V8GenModule{};
        return false;
      }
      out->uses_string_builtins = true;
      out->exports.push_back(FunctionPort{
          "", "main",
          FunctionSignature{{ValueType::I32()}, {ValueType::I32()}}});
      out->exported_globals.emplace_back("call_target_index");
      break;
    }
    case V8GenEntryPoint::kRevec: {
      wire_bytes = iwf::GenerateWasmModuleForRevec(&zone, data);
      if (wire_bytes.empty()) {
        *out = V8GenModule{};
        return false;
      }
      out->uses_string_builtins = true;
      out->exports.push_back(FunctionPort{
          "", "main",
          FunctionSignature{
              {ValueType::I32(), ValueType::I32(), ValueType::I32()},
              {ValueType::I32()}}});
      break;
    }
  }

  out->bytes.assign(wire_bytes.begin(), wire_bytes.end());
  if (out->bytes.empty()) {
    *out = V8GenModule{};
    return false;
  }
  return true;
}

#else  // V8_WASM_RANDOM_FUZZERS

bool HasV8RandomModuleGenerator() { return false; }

bool GenerateV8WasmModule(const V8GenRequest& /*request*/, V8GenModule* out) {
  if (out != nullptr) {
    *out = V8GenModule{};
  }
  return false;
}

#endif  // V8_WASM_RANDOM_FUZZERS

}  // namespace wasm
}  // namespace redline
