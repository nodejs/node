// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --expose-gc --random-reshuffle-builtins

// 1. Verify PC -> Builtin ID reverse lookup (EmbeddedData::TryLookupCode /
// FromBlobForPc / Builtins::NameForStackTrace) across reshuffled JS builtins.
function assertBuiltinInStack(fn, expectedPattern) {
  let stack = '';
  try {
    fn();
  } catch (e) {
    stack = e.stack;
  }
  assertTrue(expectedPattern.test(stack),
             'Expected ' + expectedPattern + ' in stack:\n' + stack);
}

assertBuiltinInStack(
    () => [1].map(() => { throw new Error('map'); }), /Array\.map/);
assertBuiltinInStack(
    () => [2, 1].sort(() => { throw new Error('sort'); }), /Array\.sort/);
assertBuiltinInStack(
    () => JSON.parse('{"a":1}', () => { throw new Error('json'); }),
    /JSON\.parse/);
assertBuiltinInStack(
    () => [1].filter(() => { throw new Error('filter'); }), /Array\.filter/);

// 2. Exercise cross-builtin PC-relative tail-calls/calls: polymorphic/megamorphic
// ICs, Proxy traps, RegExp/String builtins, TypedArrays, BigInt, and Promises.
function testCrossBuiltinChains() {
  const shapes = [
    {x: 1, a: 0}, {b: 0, x: 2}, {c: 0, d: 0, x: 3},
    {e: 0, f: 0, g: 0, x: 4}, {h: 0, i: 0, j: 0, k: 0, x: 5},
    {l: 0, m: 0, n: 0, o: 0, p: 0, x: 6},
  ];
  const readX = o => o.x;
  let icSum = 0;
  for (let r = 0; r < 10; r++) {
    for (const s of shapes) icSum += readX(s);
  }
  assertEquals(210, icSum);

  const proxy = new Proxy({v: 10}, {
    get(t, k, r) { return Reflect.get(t, k, r) + 1; },
    set(t, k, val, r) { return Reflect.set(t, k, val * 2, r); },
  });
  proxy.v = 7;
  assertEquals(15, proxy.v);

  assertEquals('a[1]b[2]c[3]', 'a1b2c3'.replace(/(\d)/g, '[$1]'));

  const ta = new Int32Array([9, 3, 7, 1, 5]);
  ta.sort();
  assertEquals([1, 3, 5, 7, 9], Array.from(ta));

  assertEquals(1234567890123456789n,
               (1234567890123456789000n / 1000n));

  let asyncResult = 0;
  (async function() {
    const vals = await Promise.all([Promise.resolve(19), 23]);
    asyncResult = vals[0] + vals[1];
  })();
  %PerformMicrotaskCheckpoint();
  assertEquals(42, asyncResult);
}
testCrossBuiltinChains();

// 3. Exercise compiler tiers (Ignition -> Maglev/TurboFan), OSR, and eager +
// lazy deoptimization across builtin frames. (Sparkplug %CompileBaseline checks
// live in test/mjsunit/baseline/random-reshuffle-builtins.js.)
function Point(x, y) {
  this.x = x;
  this.y = y;
  if (x < 0) {
    gc();
    throw new Error('negative: ' + x);
  }
}

function compute(arr, ctor) {
  const mapped = arr.map((v, i) => new ctor(v, i));
  let sum = 0;
  for (const p of mapped) {
    sum += p.x + p.y;
  }
  return sum;
}

assertEquals(9, compute([1, 2, 3], Point));

%PrepareFunctionForOptimization(Point);
%PrepareFunctionForOptimization(compute);
assertEquals(9, compute([1, 2, 3], Point));
%OptimizeFunctionOnNextCall(Point);
%OptimizeFunctionOnNextCall(compute);
assertEquals(9, compute([1, 2, 3], Point));

// Lazy deopt + exception unwinding through construct stub and Array.map builtins.
assertThrows(() => compute([1, -1, 3], Point), Error);
assertEquals(12, compute([2, 3, 4], Point));

// OSR inside loop calling builtins.
function osrLoop() {
  let acc = 0;
  for (let i = 0; i < 60; i++) {
    acc += Number(String(i));
    if (i === 25) %OptimizeOsr();
  }
  return acc;
}
%PrepareFunctionForOptimization(osrLoop);
assertEquals(1770, osrLoop());

// 4. Exercise WebAssembly <-> JS wrapper and builtin calls in CodeRange.
if (typeof WebAssembly !== 'undefined') {
  // (module
  //   (import "m" "f" (func $f (param i32) (result i32)))
  //   (func (export "g") (param i32) (result i32) local.get 0 call $f))
  const wasmBytes = new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    0x01, 0x06, 0x01, 0x60, 0x01, 0x7f, 0x01, 0x7f,
    0x02, 0x07, 0x01, 0x01, 0x6d, 0x01, 0x66, 0x00, 0x00,
    0x03, 0x02, 0x01, 0x00,
    0x07, 0x05, 0x01, 0x01, 0x67, 0x00, 0x01,
    0x0a, 0x08, 0x01, 0x06, 0x00, 0x20, 0x00, 0x10, 0x00, 0x0b,
  ]);
  const mod = new WebAssembly.Module(wasmBytes);
  const inst = new WebAssembly.Instance(mod, {
    m: {
      f(x) {
        if (x < 0) throw new Error('wasm-import');
        return [x, x + 1].reduce((a, b) => a + b, 0);
      }
    }
  });
  assertEquals(21, inst.exports.g(10));
  assertThrows(() => inst.exports.g(-1), Error);
}

// 5. Verify Worker isolate sharing the same CodeRange adopts both the
// reshuffled code copy and the matching EmbeddedData lookup copy.
if (typeof Worker !== 'undefined') {
  const worker = new Worker(function() {
    onmessage = function({data}) {
      let mapInStack = false;
      try {
        [1].map(() => { throw new Error('worker-map'); });
      } catch (e) {
        mapInStack = /Array\.map/.test(e.stack);
      }
      function doubleAll(arr) {
        return arr.map(x => String(x * 2)).join(',');
      }
      %PrepareFunctionForOptimization(doubleAll);
      doubleAll(data);
      %OptimizeFunctionOnNextCall(doubleAll);
      postMessage({res: doubleAll(data), mapInStack});
    };
  }, {type: 'function'});
  worker.postMessage([3, 4, 5]);
  const msg = worker.getMessage();
  assertEquals('6,8,10', msg.res);
  assertTrue(msg.mapInStack);
  worker.terminate();
}
