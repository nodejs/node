// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
builder.addFunction('roundtrip', makeSig([kWasmExternRef], [kWasmExternRef]))
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprAnyConvertExtern,
      kGCPrefix, kExprExternConvertAny,
    ])
    .exportFunc();

const {roundtrip} = builder.instantiate().exports;

function jsRoundtrip(x) {
  return roundtrip(x);
}

%PrepareFunctionForOptimization(jsRoundtrip);
for (let i = 0; i < 4; i++) {
  jsRoundtrip(i & 1 ? 2 : 1);
}
%OptimizeFunctionOnNextCall(jsRoundtrip);

for (const v of [1.5, -1.5, 0.5, -0.5, -0, 0, 1, -1, 0x3fffffff, -0x40000000,
                 0x40000000, -0x40000001, 2 ** 31, NaN, Infinity, -Infinity]) {
  assertEquals(v, jsRoundtrip(v));
}
