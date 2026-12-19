// Copyright 2025 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --expose-fast-api --wasm-fast-api

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
let $sig_clamp = builder.addType(
    makeSig([kWasmExternRef, kWasmI32, kWasmF64, kWasmF64], [kWasmF64]));
let clamp = builder.addImport('mod', 'clamp', $sig_clamp);
builder.addFunction('main', $sig_clamp).exportFunc().addBody([
  kExprLocalGet, 0,   // .
  kExprLocalGet, 1,   // .
  kExprLocalGet, 2,   // .
  kExprLocalGet, 3,   // .
  kExprCallFunction,  // .
  clamp,              // .
]);

const fast_api = new d8.test.FastCAPI();
const bound = Function.prototype.call.bind(fast_api.clamp_compare_u64);
const instance = builder.instantiate({'mod': {'clamp': bound}});
try {
  let res = instance.exports.main(fast_api, 0, 10.0, -1.0);
  print('Result: ' + res);
} catch (e) {
  print('Caught: ' + e);
}
