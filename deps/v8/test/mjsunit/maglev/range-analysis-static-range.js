// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax --turbolev --maglev-range-verification

// StringLength preserves [0, String::kMaxLength] instead of widening to Int32.
(function testStringLength() {
  function useLength(s) {
    const len = s.length;
    let sum = 0;
    for (let i = 0; i < len; i++) {
      sum += s.charCodeAt(i);
    }
    return sum + (len + 1) + (len % 2);
  }

  %PrepareFunctionForOptimization(useLength);
  assertEquals(1, useLength(''));
  assertEquals(97 + 98 + 99 + 4 + 1, useLength('abc'));
  %OptimizeFunctionOnNextCall(useLength);
  assertEquals(1, useLength(''));
  assertEquals(97 + 98 + 99 + 4 + 1, useLength('abc'));
  assertEquals(97 + 98 + 3 + 0, useLength('ab'));
  assertOptimized(useLength);
})();

// CheckedUint32ToInt32 inherits [0, UINT32_MAX] clamped to [0, INT32_MAX], and
// still deopts on values above INT32_MAX. Use distinct function literals so
// each deopting input runs against freshly optimized code with its own feedback.
(function testCheckedUint32ToInt32() {
  const u32 = new Uint32Array([0, 5, 0x7fffffff, 0x80000000, 0xffffffff]);

  function subOne(i) {
    return u32[i] - 1;
  }
  %PrepareFunctionForOptimization(subOne);
  assertEquals(-1, subOne(0));
  assertEquals(4, subOne(1));
  %OptimizeFunctionOnNextCall(subOne);
  assertEquals(-1, subOne(0));
  assertEquals(4, subOne(1));
  assertEquals(0x7ffffffe, subOne(2));
  assertOptimized(subOne);

  const cases = [
    [function addOneMax(i) { return u32[i] + 1; }, 2, 0x80000000],
    [function addOneMinNeg(i) { return u32[i] + 1; }, 3, 0x80000001],
    [function addOneAllOnes(i) { return u32[i] + 1; }, 4, 0x100000000],
  ];
  for (const [fn, idx, expected] of cases) {
    %PrepareFunctionForOptimization(fn);
    assertEquals(1, fn(0));
    assertEquals(6, fn(1));
    %OptimizeFunctionOnNextCall(fn);
    assertEquals(1, fn(0));
    assertEquals(6, fn(1));
    assertOptimized(fn);
    assertEquals(expected, fn(idx));
  }
})();

// CheckedFloat64ToIndex accepts -0.0 as 0 (loaded from a Float64Array so -0.0
// is neither normalized to +0.0 nor folded away) and deopts on each non-Int32
// value from freshly optimized code.
(function testCheckedFloat64ToIndex() {
  const arr = [10, 20, 30];
  const f64 = new Float64Array([0, -0.0, 1, 1.5, 0x100000000, NaN]);

  const cases = [
    [function loadFrac(i, read) {
      const d = f64[i];
      return read ? arr[d] : d;
    }, 3],
    [function loadBig(i, read) {
      const d = f64[i];
      return read ? arr[d] : d;
    }, 4],
    [function loadNaN(i, read) {
      const d = f64[i];
      return read ? arr[d] : d;
    }, 5],
  ];
  for (const [fn, badIdx] of cases) {
    %PrepareFunctionForOptimization(fn);
    assertEquals(1.5, fn(3, false));
    assertEquals(10, fn(0, true));
    assertEquals(20, fn(2, true));
    %OptimizeFunctionOnNextCall(fn);
    assertTrue(Object.is(-0.0, fn(1, false)));
    assertEquals(10, fn(0, true));
    assertEquals(10, fn(1, true));
    assertEquals(20, fn(2, true));
    assertOptimized(fn);
    assertEquals(undefined, fn(badIdx, true));
  }
})();

// CheckedFloat64ToIndex fed by a Float64 node with static range
// [0, UINT32_MAX] clamps to [0, INT32_MAX] and deopts above INT32_MAX.
(function testCheckedFloat64ToIndexFromUint32() {
  const arr = [10, 20, 30];
  function loadAtUint32(v, read) {
    const d = (v >>> 0) + 0;
    return read ? arr[d] : d;
  }

  %PrepareFunctionForOptimization(loadAtUint32);
  assertEquals(0xffffffff, loadAtUint32(-1, false));
  assertEquals(10, loadAtUint32(0, true));
  assertEquals(20, loadAtUint32(1, true));
  %OptimizeFunctionOnNextCall(loadAtUint32);
  assertEquals(10, loadAtUint32(0, true));
  assertEquals(20, loadAtUint32(1, true));
  assertOptimized(loadAtUint32);
  assertEquals(undefined, loadAtUint32(-1, true));
})();

// CheckedFloat64ToIndex fed by [-UINT32_MAX, 0] clamps the lower bound to
// [INT32_MIN, 0] and deopts on negative and below-INT32_MIN values.
(function testCheckedFloat64ToIndexNegativeUint32() {
  const arr = [10, 20, 30];
  const cases = [
    [function loadNegOne(v, read) {
      const d = 0 - (v >>> 0);
      return read ? arr[d] : d;
    }, 1],
    [function loadBelowMin(v, read) {
      const d = 0 - (v >>> 0);
      return read ? arr[d] : d;
    }, 0x80000001],
    [function loadNegMax(v, read) {
      const d = 0 - (v >>> 0);
      return read ? arr[d] : d;
    }, -1],
  ];
  for (const [fn, badV] of cases) {
    %PrepareFunctionForOptimization(fn);
    assertEquals(-0xffffffff, fn(-1, false));
    assertEquals(10, fn(0, true));
    %OptimizeFunctionOnNextCall(fn);
    assertEquals(10, fn(0, true));
    assertOptimized(fn);
    assertEquals(undefined, fn(badV, true));
  }
})();

// CheckedFloat64ToIndex fed by a range disjoint from Int32
// ([0x100000000, 0x1ffffffff]) falls back to non-empty Range::Int32() and
// still deopts cleanly when reached.
(function testCheckedFloat64ToIndexDisjoint() {
  const arr = [10, 20, 30];
  function getElem(a, k, doLoad) {
    return doLoad ? a[k] : k;
  }
  function loadDisjoint(v, doLoad) {
    const d = (v >>> 0) + 0x100000000;
    return getElem(arr, d, doLoad);
  }

  %PrepareFunctionForOptimization(getElem);
  assertEquals(10, getElem(arr, 0, true));
  assertEquals(20, getElem(arr, 1, true));
  %PrepareFunctionForOptimization(loadDisjoint);
  assertEquals(0x100000000, loadDisjoint(0, false));
  assertEquals(0x1ffffffff, loadDisjoint(-1, false));
  %OptimizeFunctionOnNextCall(loadDisjoint);
  assertEquals(0x100000000, loadDisjoint(0, false));
  assertOptimized(loadDisjoint);
  assertEquals(undefined, loadDisjoint(0, true));
})();
