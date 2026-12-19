// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --turbo-optimize-inlined-js-wasm-wrappers --allow-natives-syntax
// Flags: --expose-gc --max-semi-space-size=1

'use strict';

d8.file.execute('test/mjsunit/wasm/wasm-module-builder.js');

const builder = new WasmModuleBuilder();
builder.addFunction('id', kSig_i_i).addBody([kExprLocalGet, 0]).exportFunc();
const emptyStruct = builder.addStruct([]);
builder.addFunction('makeEmpty', makeSig([], [kWasmAnyRef]))
    .addBody([kGCPrefix, kExprStructNewDefault, emptyStruct])
    .exportFunc();
const wasm = builder.instantiate().exports;
const wasmId = wasm.id;

class Known {
  constructor() {
    this.marker = 1;
  }
  get value() {
    throw 42;
  }
}
const known = new Known();
const knownGetter =
    Object.getOwnPropertyDescriptor(Known.prototype, 'value').get;
const numberGetter = function() {
  return Number(this);
};
Object.defineProperty(Number.prototype, 'value', {get: numberGetter});

function makeHolder(value) {
  return {value};
}

%PrepareFunctionForOptimization(makeHolder);
%PrepareFunctionForOptimization(knownGetter);
%PrepareFunctionForOptimization(numberGetter);

const alwaysTrue = () => true;
const alwaysFalse = () => false;

makeHolder(1);
makeHolder({});

// Direct hoisting of ChangeTaggedSignedToInt32 above its ObjectIsSmi guard.
(function TestDirectUntagHoisting() {
  function tail(training, x, hook, z) {
    if (hook()) {
      const holder = makeHolder(x);
      (training || holder.value).marker;
      const n = x.value;
      return ((n ^ '0x34560122') >>> '') - z;
    }
  }

  function test(raw, hook, c1, c2) {
    const x = makeHolder(new Object(raw)).value;
    const z = wasmId(0);
    while (true) {
      if (c1) return tail(null, x, hook, z);
      if (c2) return tail(null, x, hook, z);
    }
  }

  %PrepareFunctionForOptimization(tail);
  %PrepareFunctionForOptimization(test);

  for (let i = 0; i < 4; i++) {
    try {
      tail(null, known, alwaysTrue, '');
    } catch (e) {
      assertEquals(42, e);
    }
    assertEquals(0x34560122, tail(known, 0, alwaysTrue, ''));
    assertEquals(undefined, test(0, alwaysFalse, i & 1, true));
  }

  %OptimizeFunctionOnNextCall(test);
  assertEquals(undefined, test(true, () => {
    gc();
    return false;
  }, false, true));
})();

// Same direct hoisting bug via DoJSToNumberOrNumericTruncatesToFloat64.
(function TestDirectFloat64UntagHoisting() {
  function tail(training, x, hook, z) {
    if (hook()) {
      const holder = makeHolder(x);
      (training || holder.value).marker;
      const n = x.value * '1';
      return ((n ^ '0x34560122') >>> '') - z;
    }
  }

  function test(raw, hook, c1, c2) {
    const x = makeHolder(new Object(raw)).value;
    const z = wasmId(0);
    while (true) {
      if (c1) return tail(null, x, hook, z);
      if (c2) return tail(null, x, hook, z);
    }
  }

  %PrepareFunctionForOptimization(tail);
  %PrepareFunctionForOptimization(test);

  for (let i = 0; i < 4; i++) {
    try {
      tail(null, known, alwaysTrue, '');
    } catch (e) {
      assertEquals(42, e);
    }
    assertEquals(0x34560122, tail(known, 0, alwaysTrue, ''));
    assertEquals(undefined, test(0, alwaysFalse, i & 1, true));
  }

  %OptimizeFunctionOnNextCall(test);
  assertEquals(undefined, test(true, () => {
    gc();
    return false;
  }, false, true));
})();

// EarlyOptimizationPhase folding ChangeInt32ToTagged(ChangeTaggedSignedToInt32)
// must not drop a non-Start control dependency and let downstream untagging
// hoist above the guard.
let sink = null;
(function TestRetaggedFoldPreservesControl() {
  function tail(training, x, hook, z) {
    if (hook()) {
      const holder = makeHolder(x);
      (training || holder.value).marker;
      const m = x.value ^ '0';
      const s = z ? true : m;
      if (z) return s;
      return ((s ^ '0x34560122') >>> '') - z;
    }
  }

  function test(raw, hook, c1, c2) {
    const x = makeHolder(new Object(raw)).value;
    const z = wasmId(0);
    while (true) {
      if (c1) return tail(null, x, hook, z);
      if (c2) return tail(null, x, hook, z);
    }
  }

  %PrepareFunctionForOptimization(tail);
  %PrepareFunctionForOptimization(test);

  for (let i = 0; i < 4; i++) {
    try {
      tail(null, known, alwaysTrue, '');
    } catch (e) {
      assertEquals(42, e);
    }
    assertEquals(0x34560122, tail(known, 0, alwaysTrue, ''));
    assertEquals(true, tail(known, 0, alwaysTrue, '1'));
    assertEquals(undefined, test(0, alwaysFalse, i & 1, true));
    assertEquals(undefined, test(known, alwaysFalse, i & 1, true));
    assertEquals(undefined, test(wasm.makeEmpty(), alwaysFalse, i & 1, true));
  }

  %OptimizeFunctionOnNextCall(test);
  for (let phase = 0; phase < 3; phase++) {
    if (phase > 0) sink = phase + 0.5;
    for (let i = 0; i < 40000; i++) {
      assertEquals(undefined, test(wasm.makeEmpty(), alwaysFalse, true, false));
    }
  }
})();
