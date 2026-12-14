// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Internal conversion from V8 WebAssembly value types to Redline value types.
// Include this header only from `.cc` files under `experimental/redline/wasm/`.

#ifndef V8_EXPERIMENTAL_REDLINE_WASM_V8_VALUE_TYPE_H_
#define V8_EXPERIMENTAL_REDLINE_WASM_V8_VALUE_TYPE_H_

#include "experimental/redline/base/log.h"
#include "experimental/redline/wasm/typing.h"
#include "src/wasm/value-type.h"

namespace redline {
namespace wasm {

inline ValueType ConvertV8ValueType(v8::internal::wasm::ValueType vt) {
  namespace iw = v8::internal::wasm;
  if (vt.is_numeric()) {
    switch (vt.numeric_kind()) {
      case iw::NumericKind::kI32:
        return ValueType::I32();
      case iw::NumericKind::kI64:
        return ValueType::I64();
      case iw::NumericKind::kF32:
        return ValueType::F32();
      case iw::NumericKind::kF64:
        return ValueType::F64();
      case iw::NumericKind::kS128:
        return ValueType::V128();
      case iw::NumericKind::kI8:
        return ValueType{ValueTypeKind::kI8};
      case iw::NumericKind::kI16:
        return ValueType{ValueTypeKind::kI16};
      case iw::NumericKind::kF16:
        return ValueType{ValueTypeKind::kF16};
    }
    Fatal("wasm: unexpected V8 numeric kind %u",
          static_cast<unsigned>(vt.numeric_kind()));
  }
  if (vt.has_index()) {
    return ValueType::IndexedRef(vt.ref_index().index, vt.is_nullable(),
                                 vt.is_exact(),
                                 static_cast<bool>(vt.is_shared()));
  }
  const bool nullable = vt.is_nullable();
  const bool shared = static_cast<bool>(vt.is_shared());
  switch (vt.generic_kind()) {
    case iw::GenericKind::kVoid:
      return ValueType{ValueTypeKind::kVoid};
    case iw::GenericKind::kTop:
      return ValueType{ValueTypeKind::kTop};
    case iw::GenericKind::kBottom:
      return ValueType{ValueTypeKind::kBottom};
    case iw::GenericKind::kExternString:
      return ValueType::AbstractRef(ValueTypeKind::kExternString, nullable,
                                    shared);
    case iw::GenericKind::kFunc:
      return ValueType::AbstractRef(ValueTypeKind::kFuncRef, nullable, shared);
    case iw::GenericKind::kExtern:
      return ValueType::AbstractRef(ValueTypeKind::kExternRef, nullable,
                                    shared);
    case iw::GenericKind::kAny:
      return ValueType::AbstractRef(ValueTypeKind::kAnyRef, nullable, shared);
    case iw::GenericKind::kEq:
      return ValueType::AbstractRef(ValueTypeKind::kEqRef, nullable, shared);
    case iw::GenericKind::kI31:
      return ValueType::AbstractRef(ValueTypeKind::kI31Ref, nullable, shared);
    case iw::GenericKind::kStruct:
      return ValueType::AbstractRef(ValueTypeKind::kStructRef, nullable,
                                    shared);
    case iw::GenericKind::kArray:
      return ValueType::AbstractRef(ValueTypeKind::kArrayRef, nullable, shared);
    case iw::GenericKind::kExn:
      return ValueType::AbstractRef(ValueTypeKind::kExnRef, nullable, shared);
    case iw::GenericKind::kCont:
      return ValueType::AbstractRef(ValueTypeKind::kContRef, nullable, shared);
    case iw::GenericKind::kWaitqueue:
      return ValueType::AbstractRef(ValueTypeKind::kWaitqueueRef, nullable,
                                    shared);
    case iw::GenericKind::kNone:
      return ValueType::AbstractRef(ValueTypeKind::kNoneRef, nullable, shared);
    case iw::GenericKind::kNoFunc:
      return ValueType::AbstractRef(ValueTypeKind::kNoFuncRef, nullable,
                                    shared);
    case iw::GenericKind::kNoExtern:
      return ValueType::AbstractRef(ValueTypeKind::kNoExternRef, nullable,
                                    shared);
    case iw::GenericKind::kNoExn:
      return ValueType::AbstractRef(ValueTypeKind::kNoExnRef, nullable, shared);
    case iw::GenericKind::kNoCont:
      return ValueType::AbstractRef(ValueTypeKind::kNoContRef, nullable,
                                    shared);
    case iw::GenericKind::kNoWaitqueue:
      return ValueType::AbstractRef(ValueTypeKind::kNoWaitqueueRef, nullable,
                                    shared);
    case iw::GenericKind::kString:
      return ValueType::AbstractRef(ValueTypeKind::kStringRef, nullable,
                                    shared);
    case iw::GenericKind::kStringViewWtf8:
      return ValueType::AbstractRef(ValueTypeKind::kStringViewWtf8, nullable,
                                    shared);
    case iw::GenericKind::kStringViewWtf16:
      return ValueType::AbstractRef(ValueTypeKind::kStringViewWtf16, nullable,
                                    shared);
    case iw::GenericKind::kStringViewIter:
      return ValueType::AbstractRef(ValueTypeKind::kStringViewIter, nullable,
                                    shared);
  }
  Fatal("wasm: unexpected V8 generic kind %u",
        static_cast<unsigned>(vt.generic_kind()));
}

}  // namespace wasm
}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_WASM_V8_VALUE_TYPE_H_
