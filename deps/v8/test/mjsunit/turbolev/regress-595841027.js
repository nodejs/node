// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax --turbolev --turboshaft-verify-load-elimination
// Flags: --gc-global

function makeObj() {
  const o = {};
  o.a = 1;
  return o;
}

const obj = makeObj();

function* f(o, doYield) {
  let sum = 0;
  let sink = null;
  for (const k in o) {
    sum += o[k];
    sink = {a: sum};
    sum += o[k];
    if (doYield) yield 1;
  }
  return [sum, sink];
}

%PrepareFunctionForOptimization(f);
assertEquals(2, f(obj, false).next().value[0]);
assertEquals(2, f(obj, false).next().value[0]);
%OptimizeFunctionOnNextCall(f);

// The GC trims the descriptor array shared with this dead child map and
// thereby sets owns_descriptors in the bit_field3 of obj's map.
(function createDeadChildMap() {
  const tmp = makeObj();
  Object.defineProperty(tmp, "c", {});
})();

const gen = f(obj, false);
// Let the allocation in the loop trigger a GC between the two keyed loads.
%SimulateNewspaceFull();
assertEquals(2, gen.next().value[0]);
