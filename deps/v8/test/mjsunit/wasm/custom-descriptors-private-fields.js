// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --wasm-custom-descriptors --wasm-merged-descriptors

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
builder.startRecGroup();
const $desc = builder.nextTypeIndex() + 1;
const $struct = builder.addStruct({
  fields: [makeField(kWasmI32, true)],
  descriptor: $desc,
});
/* $desc */ builder.addStruct({
  fields: [makeField(kWasmI32, true)],
  describes: $struct,
});
builder.endRecGroup();
const $array = builder.addArray(kWasmI32);

builder.addFunction('makeDesc', makeSig([], [wasmRefType($desc)]))
    .exportFunc()
    .addBody([kGCPrefix, kExprStructNewDefault, $desc]);

builder.addFunction('makeStruct', makeSig([], [wasmRefType($struct)]))
    .exportFunc()
    .addBody([
      kGCPrefix, kExprStructNewDefault, $desc,
      kGCPrefix, kExprStructNewDefaultDesc, $struct,
    ]);

builder.addFunction('makeArray', makeSig([], [wasmRefType($array)]))
    .exportFunc()
    .addBody([
      kExprI32Const, 1,
      kGCPrefix, kExprArrayNewDefault, $array,
    ]);

builder.addFunction('isDesc', makeSig([kWasmExternRef], [kWasmI32]))
    .exportFunc()
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprAnyConvertExtern,
      kGCPrefix, kExprRefTest, $desc,
    ]);

const instance = builder.instantiate();
const desc = instance.exports.makeDesc();
const struct = instance.exports.makeStruct();
const array = instance.exports.makeArray();

class Base {
  constructor(o) {
    return o;
  }
}
class DerivedWithPrivateField extends Base {
  #field = 42;
  static setField(o) {
    o.#field = 1;
  }
}
class DerivedWithPrivateMethod extends Base {
  #method() {}
}

// WasmCustomMapWrapper (merged descriptors) must reject private fields and
// methods even when --js-nonextensible-applies-to-private is disabled,
// matching WasmStruct and WasmArray.
for (let i = 0; i < 3; i++) {
  for (const obj of [desc, struct, array]) {
    assertThrows(
        () => new DerivedWithPrivateField(obj), TypeError,
        /Cannot define property #field, object is not extensible/);
    assertThrows(
        () => DerivedWithPrivateField.setField(obj), TypeError,
        /Cannot write private member #field to an object whose class did not declare it/);
    assertThrows(
        () => new DerivedWithPrivateMethod(obj), TypeError,
        /Cannot add private methods of class DerivedWithPrivateMethod, object is not extensible/);
    assertThrows(
        () => Error.captureStackTrace(obj), TypeError,
        /Cannot define property stack, object is not extensible/);
  }
  assertEquals(1, instance.exports.isDesc(desc));
}
