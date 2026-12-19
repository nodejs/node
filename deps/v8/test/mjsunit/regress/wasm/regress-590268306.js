// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
const superStruct = builder.addStruct([]);
const immutStruct = builder.addStruct(
    {fields: [makeField(kWasmI32, false)], supertype: superStruct});
const mutStruct = builder.addStruct(
    {fields: [makeField(kWasmI32, true)], supertype: superStruct});

builder.addFunction('makeImmut', makeSig([kWasmI32], [kWasmExternRef]))
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprStructNew, immutStruct,
      kGCPrefix, kExprExternConvertAny,
    ])
    .exportFunc();

builder.addFunction('makeMut', makeSig([kWasmI32], [kWasmExternRef]))
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprStructNew, mutStruct,
      kGCPrefix, kExprExternConvertAny,
    ])
    .exportFunc();

builder.addFunction('castSuper', makeSig([kWasmExternRef], [kWasmExternRef]))
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprAnyConvertExtern,
      kGCPrefix, kExprRefCast, superStruct,
      kGCPrefix, kExprExternConvertAny,
    ])
    .exportFunc();

builder.addFunction('getImmut', makeSig([kWasmExternRef], [kWasmI32]))
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprAnyConvertExtern,
      kGCPrefix, kExprRefCast, immutStruct,
      kGCPrefix, kExprStructGet, immutStruct, 0,
    ])
    .exportFunc();

builder.addFunction('getMut', makeSig([kWasmExternRef], [kWasmI32]))
    .addBody([
      kExprLocalGet, 0,
      kGCPrefix, kExprAnyConvertExtern,
      kGCPrefix, kExprRefCast, mutStruct,
      kGCPrefix, kExprStructGet, mutStruct, 0,
    ])
    .exportFunc();

const {makeImmut, makeMut, castSuper, getImmut, getMut} =
    builder.instantiate().exports;

const immut = makeImmut(1);
const mut0 = makeMut(0);
const mut1 = makeMut(1);

// Trigger DeadCodeElimination collapsing a Loop to Dead while its attached
// EffectPhi still has a cached AbstractState in WasmLoadElimination.
function helper(p1, p2, c1, n, c2, c3, c4) {
  let sup = castSuper(p1);
  let sum = getImmut(p1);
  let q = c1 ? sup : p2;
  for (let k = 0; k < n; k++) {
    // Inner loop prevents outer loop peeling.
    for (let m = 0; m < n; m++) {
      sum += m;
    }
    let a = getMut(q);
    // Delay control/effect dead-code propagation so the DeadValue chain
    // collapses `if (a === 0)` first.
    if (c2) sum += 1;
    if (c3) sum += 2;
    if (c4) sum += 4;
    if (a === 0) {
      sum += 1;
    } else {
      // Nested loop keeps the inner loop header unpeeled with an EffectPhi.
      for (let j = 0; j < n; j++) {
        for (let r = 0; r < n; r++) sum += 2;
      }
    }
    sum += getMut(c1 ? sup : p2);
    q = p2;
  }
  return sum;
}

function outer(p1, p2, n, c2, c3, c4) {
  return helper(p1, p2, true, n, c2, c3, c4);
}

%PrepareFunctionForOptimization(helper);
%PrepareFunctionForOptimization(outer);
for (let i = 0; i < 8; i++) {
  const c2 = (i & 1) !== 0;
  const c3 = (i & 2) !== 0;
  const c4 = (i & 4) !== 0;
  helper(immut, c2 ? mut0 : mut1, false, 2, c2, c3, c4);
  outer(immut, mut0, 0, c2, c3, c4);
}
%OptimizeFunctionOnNextCall(outer);
assertEquals(1, outer(immut, mut0, 0, true, true, true));
assertTraps(kTrapIllegalCast, () => outer(immut, mut0, 2, true, true, true));
