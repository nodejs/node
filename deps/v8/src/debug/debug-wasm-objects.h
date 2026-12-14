// Copyright 2021 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_DEBUG_DEBUG_WASM_OBJECTS_H_
#define V8_DEBUG_DEBUG_WASM_OBJECTS_H_

#if !V8_ENABLE_WEBASSEMBLY
#error This header should only be included if WebAssembly is enabled.
#endif  // !V8_ENABLE_WEBASSEMBLY

#include <memory>

#include "src/objects/js-objects.h"

// Has to be the last include (doesn't have include guards):
#include "src/objects/object-macros.h"

namespace v8 {
namespace debug {
class ScopeIterator;
}  // namespace debug

namespace internal {
namespace wasm {
class WasmValue;
}  // namespace wasm

class ArrayList;
class WasmFrame;
class WasmInstanceObject;
#if V8_ENABLE_DRUMBRAKE
class WasmInterpreterEntryFrame;
#endif  // V8_ENABLE_DRUMBRAKE
class WasmModuleObject;
class WasmTableObject;

V8_OBJECT class V8_EXPORT_PRIVATE WasmValueObject : public JSObject {
  V8_IT_NO_AUTO_DISPATCH;

 public:
  // Dispatched behavior.
  DECL_PRINTER(WasmValueObject)
  DECL_VERIFIER(WasmValueObject)

  // In-object properties ("type" and "value").
  enum { kTypeIndex, kValueIndex, kInObjectFieldCount };
  static constexpr int kTypeOffset = kHeaderSize + kTypeIndex * kTaggedSize;
  static constexpr int kValueOffset = kHeaderSize + kValueIndex * kTaggedSize;
  static constexpr int kSize =
      kHeaderSize + (kTaggedSize * kInObjectFieldCount);

  bool HasInitialLayout() const;
  static DirectHandle<String> GetType(Isolate* isolate,
                                      DirectHandle<WasmValueObject> object);

  static DirectHandle<WasmValueObject> New(Isolate* isolate,
                                           DirectHandle<String> type,
                                           DirectHandle<Object> value);
  static DirectHandle<WasmValueObject> New(Isolate* isolate,
                                           const wasm::WasmValue& value);

 private:
  DISALLOW_IMPLICIT_CONSTRUCTORS(WasmValueObject);
} V8_OBJECT_END;

DirectHandle<JSObject> GetWasmDebugProxy(WasmFrame* frame);

std::unique_ptr<debug::ScopeIterator> GetWasmScopeIterator(WasmFrame* frame);

#if V8_ENABLE_DRUMBRAKE
std::unique_ptr<debug::ScopeIterator> GetWasmInterpreterScopeIterator(
    WasmInterpreterEntryFrame* frame);
#endif  // V8_ENABLE_DRUMBRAKE

DirectHandle<String> GetWasmFunctionDebugName(
    Isolate* isolate, DirectHandle<WasmTrustedInstanceData> instance_data,
    uint32_t func_index);

DirectHandle<ArrayList> AddWasmInstanceObjectInternalProperties(
    Isolate* isolate, DirectHandle<ArrayList> result,
    DirectHandle<WasmInstanceObject> instance);

DirectHandle<ArrayList> AddWasmModuleObjectInternalProperties(
    Isolate* isolate, DirectHandle<ArrayList> result,
    DirectHandle<WasmModuleObject> module_object);

DirectHandle<ArrayList> AddWasmTableObjectInternalProperties(
    Isolate* isolate, DirectHandle<ArrayList> result,
    DirectHandle<WasmTableObject> table);

}  // namespace internal
}  // namespace v8

#include "src/objects/object-macros-undef.h"

#endif  // V8_DEBUG_DEBUG_WASM_OBJECTS_H_
