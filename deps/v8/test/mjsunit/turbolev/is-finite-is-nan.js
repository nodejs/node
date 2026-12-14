// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbofan

(function TestTurbolevFloat64AndBranches() {
  function loopFilter(arr, obj) {
    let sum = 0.0;
    for (let i = 0; i < arr.length; ++i) {
      const s = obj.scale;
      const v = arr[i];
      if (!isFinite(v)) continue;
      if (Number.isNaN(v)) continue;
      sum += v * obj.scale + s;
    }
    return sum;
  }

  function predicatesFloat64(a, b) {
    const x = a + b;
    return [
      Number.isFinite(x),
      !Number.isFinite(x),
      Number.isNaN(x),
      !Number.isNaN(x),
      isFinite(x),
      !isFinite(x),
      isNaN(x),
      !isNaN(x),
    ];
  }

  function branchesFloat64(a, b) {
    const x = a + b;
    let mask = 0;
    if (Number.isFinite(x)) mask |= 1;
    if (!Number.isFinite(x)) mask |= 2;
    if (Number.isNaN(x)) mask |= 4;
    if (!Number.isNaN(x)) mask |= 8;
    if (isFinite(x)) mask |= 16;
    if (!isFinite(x)) mask |= 32;
    if (isNaN(x)) mask |= 64;
    if (!isNaN(x)) mask |= 128;
    return mask;
  }

  const arr = new Float64Array([1.5, NaN, Infinity, -Infinity, 2.5, -0.0]);
  const obj = { scale: 2.0 };

  %PrepareFunctionForOptimization(loopFilter);
  %PrepareFunctionForOptimization(predicatesFloat64);
  %PrepareFunctionForOptimization(branchesFloat64);

  assertEquals(14.0, loopFilter(arr, obj));
  predicatesFloat64(1.5, 2.5);
  predicatesFloat64(Infinity, 1.0);
  predicatesFloat64(NaN, 1.0);
  branchesFloat64(1.5, 2.5);
  branchesFloat64(Infinity, 1.0);
  branchesFloat64(NaN, 1.0);

  %OptimizeFunctionOnNextCall(loopFilter);
  %OptimizeFunctionOnNextCall(predicatesFloat64);
  %OptimizeFunctionOnNextCall(branchesFloat64);

  assertEquals(14.0, loopFilter(arr, obj));
  assertEquals([true, false, false, true, true, false, false, true],
               predicatesFloat64(1.5, 2.5));
  assertEquals([true, false, false, true, true, false, false, true],
               predicatesFloat64(-0.0, -0.0));
  assertEquals([false, true, false, true, false, true, false, true],
               predicatesFloat64(Infinity, 1.0));
  assertEquals([false, true, false, true, false, true, false, true],
               predicatesFloat64(-Infinity, 1.0));
  assertEquals([false, true, true, false, false, true, true, false],
               predicatesFloat64(NaN, 1.0));
  assertEquals([false, true, true, false, false, true, true, false],
               predicatesFloat64(Infinity, -Infinity));

  assertEquals(1 | 8 | 16 | 128, branchesFloat64(1.5, 2.5));
  assertEquals(2 | 8 | 32 | 128, branchesFloat64(Infinity, 1.0));
  assertEquals(2 | 8 | 32 | 128, branchesFloat64(-Infinity, 1.0));
  assertEquals(2 | 4 | 32 | 64, branchesFloat64(NaN, 1.0));

  assertOptimized(loopFilter);
  assertOptimized(predicatesFloat64);
  assertOptimized(branchesFloat64);
})();

(function TestTurbolevTaggedAndHoleyDouble() {
  function checkTagged(x) {
    return [Number.isFinite(x), Number.isNaN(x)];
  }

  function checkHoley(arr, i) {
    const v = arr[i];
    return [Number.isFinite(v), Number.isNaN(v), isFinite(v), isNaN(v)];
  }

  function checkUndefinedDoublePhi(flag, a, b) {
    const v = flag ? undefined : a + b;
    return [Number.isFinite(v), Number.isNaN(v), isFinite(v), isNaN(v)];
  }

  function checkKnownHeapObject(useObj, box) {
    const v = useObj ? { a: 1 } : box.v;
    return [Number.isFinite(v), Number.isNaN(v)];
  }

  const holey = [1.5, , -0.0, NaN, Infinity, -Infinity];
  const makeBox = v => {
    const b = { v: 1 };
    b.v = v;
    return b;
  };
  const numBox = makeBox(1.5);

  %PrepareFunctionForOptimization(checkTagged);
  %PrepareFunctionForOptimization(checkHoley);
  %PrepareFunctionForOptimization(checkUndefinedDoublePhi);
  %PrepareFunctionForOptimization(checkKnownHeapObject);

  checkTagged(0);
  checkTagged(1.5);
  checkTagged(NaN);
  checkTagged(Infinity);
  checkTagged("abc");
  for (let i = 0; i < holey.length; ++i) checkHoley(holey, i);
  checkUndefinedDoublePhi(true, 1.0, 2.0);
  checkUndefinedDoublePhi(false, 1.0, 2.5);
  checkKnownHeapObject(true, numBox);
  checkKnownHeapObject(true, numBox);
  checkKnownHeapObject(false, numBox);
  checkKnownHeapObject(false, makeBox(2.5));

  %OptimizeFunctionOnNextCall(checkTagged);
  %OptimizeFunctionOnNextCall(checkHoley);
  %OptimizeFunctionOnNextCall(checkUndefinedDoublePhi);
  %OptimizeFunctionOnNextCall(checkKnownHeapObject);

  assertEquals([true, false], checkTagged(0));
  assertEquals([true, false], checkTagged(42));
  assertEquals([true, false], checkTagged(-0.0));
  assertEquals([true, false], checkTagged(Number.MAX_VALUE));
  assertEquals([true, false], checkTagged(Number.MIN_VALUE));
  assertEquals([false, false], checkTagged(Infinity));
  assertEquals([false, false], checkTagged(-Infinity));
  assertEquals([false, true], checkTagged(NaN));
  assertEquals([false, false], checkTagged(undefined));
  assertEquals([false, false], checkTagged(null));
  assertEquals([false, false], checkTagged("42"));
  assertEquals([false, false], checkTagged({}));
  assertEquals([false, false], checkTagged(Symbol()));
  assertEquals([false, false], checkTagged(1n));

  assertEquals([true, false, true, false], checkHoley(holey, 0));
  assertEquals([false, false, false, true], checkHoley(holey, 1));
  assertEquals([true, false, true, false], checkHoley(holey, 2));
  assertEquals([false, true, false, true], checkHoley(holey, 3));
  assertEquals([false, false, false, false], checkHoley(holey, 4));
  assertEquals([false, false, false, false], checkHoley(holey, 5));

  assertEquals([false, false, false, true],
               checkUndefinedDoublePhi(true, 1.0, 2.0));
  assertEquals([true, false, true, false],
               checkUndefinedDoublePhi(false, 1.0, 2.5));
  assertEquals([false, true, false, true],
               checkUndefinedDoublePhi(false, NaN, 1.0));
  assertEquals([false, false, false, false],
               checkUndefinedDoublePhi(false, Infinity, 1.0));

  assertEquals([false, false], checkKnownHeapObject(true, numBox));
  assertEquals([true, false], checkKnownHeapObject(false, makeBox(1.5)));
  assertEquals([false, false], checkKnownHeapObject(false, makeBox(Infinity)));
  assertEquals([false, true], checkKnownHeapObject(false, makeBox(NaN)));

  assertOptimized(checkTagged);
  assertOptimized(checkHoley);
  assertOptimized(checkUndefinedDoublePhi);
  assertOptimized(checkKnownHeapObject);
})();

(function TestTurbolevGlobalSpeculation() {
  function checkGlobalIsFinite(x) {
    return isFinite(x);
  }

  function checkGlobalIsNaN(x) {
    return isNaN(x);
  }

  %PrepareFunctionForOptimization(checkGlobalIsFinite);
  %PrepareFunctionForOptimization(checkGlobalIsNaN);
  for (const [v, fin, nan] of [
    [42, true, false],
    [1.5, true, false],
    [null, true, false],
    [true, true, false],
    [undefined, false, true],
    [Infinity, false, false],
    [NaN, false, true],
  ]) {
    assertEquals(fin, checkGlobalIsFinite(v));
    assertEquals(nan, checkGlobalIsNaN(v));
  }

  %OptimizeFunctionOnNextCall(checkGlobalIsFinite);
  %OptimizeFunctionOnNextCall(checkGlobalIsNaN);
  for (const [v, fin, nan] of [
    [42, true, false],
    [-0.0, true, false],
    [null, true, false],
    [false, true, false],
    [undefined, false, true],
    [-Infinity, false, false],
    [NaN, false, true],
  ]) {
    assertEquals(fin, checkGlobalIsFinite(v));
    assertEquals(nan, checkGlobalIsNaN(v));
  }
  assertOptimized(checkGlobalIsFinite);
  assertOptimized(checkGlobalIsNaN);

  // Deopt on non-NumberOrOddball and verify no deopt loop on recompile.
  let calls = 0;
  const obj = { valueOf() { ++calls; return 7; } };
  assertTrue(checkGlobalIsFinite("42"));
  assertFalse(checkGlobalIsFinite("abc"));
  assertTrue(checkGlobalIsFinite(obj));
  assertThrows(() => checkGlobalIsFinite(Symbol()), TypeError);
  assertThrows(() => checkGlobalIsFinite(1n), TypeError);

  assertFalse(checkGlobalIsNaN("42"));
  assertTrue(checkGlobalIsNaN("abc"));
  assertFalse(checkGlobalIsNaN(obj));
  assertThrows(() => checkGlobalIsNaN(Symbol()), TypeError);
  assertThrows(() => checkGlobalIsNaN(1n), TypeError);
  assertEquals(2, calls);

  %OptimizeFunctionOnNextCall(checkGlobalIsFinite);
  %OptimizeFunctionOnNextCall(checkGlobalIsNaN);
  assertTrue(checkGlobalIsFinite("42"));
  assertFalse(checkGlobalIsFinite("abc"));
  assertTrue(checkGlobalIsFinite(obj));
  assertFalse(checkGlobalIsNaN("42"));
  assertTrue(checkGlobalIsNaN("abc"));
  assertFalse(checkGlobalIsNaN(obj));
  assertEquals(4, calls);
  assertOptimized(checkGlobalIsFinite);
  assertOptimized(checkGlobalIsNaN);
})();
