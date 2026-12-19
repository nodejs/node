// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax --turbolev

const kInt32Min = -0x80000000;
const kInt32Max = 0x7fffffff;

// All four strict `<` orientations propagate into nested branches and across
// diamond merges inside loops.
(function testFourOrientationsAndNestedBranch() {
  function sumLt(arr, flag) {
    let s = 0;
    for (let i = 0; i < arr.length; i++) {
      if (flag) s += arr[i];
      else s += 1;
      s += arr[i];
    }
    return s;
  }

  function sumGt(arr, flag) {
    let s = 0;
    for (let i = 0; arr.length > i; i++) {
      if (flag) s += arr[i];
      else s += 1;
      s += arr[i];
    }
    return s;
  }

  function sumNotGe(arr, flag) {
    let s = 0;
    for (let i = 0; ; i++) {
      if (i >= arr.length) break;
      if (flag) s += arr[i];
      else s += 1;
      s += arr[i];
    }
    return s;
  }

  function sumNotLe(arr, flag) {
    let s = 0;
    for (let i = 0; ; i++) {
      if (arr.length <= i) break;
      if (flag) s += arr[i];
      else s += 1;
      s += arr[i];
    }
    return s;
  }

  const arr = [10, 20, 30];
  for (const fn of [sumLt, sumGt, sumNotGe, sumNotLe]) {
    %PrepareFunctionForOptimization(fn);
    assertEquals(120, fn(arr, true));
    assertEquals(63, fn(arr, false));
    %OptimizeFunctionOnNextCall(fn);
    assertEquals(120, fn(arr, true));
    assertEquals(63, fn(arr, false));
    assertEquals(0, fn([], true));
    assertOptimized(fn);
  }
})();

// Signed Math.min / Math.max folding under all four strict orientations and
// both operand orders, including mixed-sign and INT32_MIN/INT32_MAX values,
// across a diamond merge.
(function testMinMaxOrientations() {
  const out = new Int32Array(5);
  function minMax(a, b, mode, flag) {
    a = a | 0;
    b = b | 0;
    let bias = 0;
    if (mode === 0) {
      if (a < b) {
        if (flag) bias = 1;
        out[0] = Math.min(a, b);
        out[1] = Math.max(a, b);
        out[2] = Math.min(b, a);
        out[3] = Math.max(b, a);
        out[4] = bias;
        return true;
      }
    } else if (mode === 1) {
      if (b > a) {
        if (flag) bias = 1;
        out[0] = Math.min(a, b);
        out[1] = Math.max(a, b);
        out[2] = Math.min(b, a);
        out[3] = Math.max(b, a);
        out[4] = bias;
        return true;
      }
    } else if (mode === 2) {
      if (a >= b) return false;
      if (flag) bias = 1;
      out[0] = Math.min(a, b);
      out[1] = Math.max(a, b);
      out[2] = Math.min(b, a);
      out[3] = Math.max(b, a);
      out[4] = bias;
      return true;
    } else {
      if (b <= a) return false;
      if (flag) bias = 1;
      out[0] = Math.min(a, b);
      out[1] = Math.max(a, b);
      out[2] = Math.min(b, a);
      out[3] = Math.max(b, a);
      out[4] = bias;
      return true;
    }
    return false;
  }

  function check(a, b, m, flag) {
    assertTrue(minMax(a, b, m, flag));
    assertEquals(a, out[0]);
    assertEquals(b, out[1]);
    assertEquals(a, out[2]);
    assertEquals(b, out[3]);
    assertEquals(flag ? 1 : 0, out[4]);
  }

  %PrepareFunctionForOptimization(minMax);
  for (let m = 0; m < 4; m++) {
    check(-5, -2, m, true);
    check(-5, 2, m, false);
    check(kInt32Min, kInt32Max, m, true);
    assertFalse(minMax(3, 3, m, true));
    assertFalse(minMax(2, -5, m, true));
  }
  %OptimizeFunctionOnNextCall(minMax);
  for (let m = 0; m < 4; m++) {
    check(-5, -2, m, true);
    check(-5, 2, m, false);
    check(2, 7, m, true);
    check(kInt32Min, kInt32Max, m, true);
    check(kInt32Min, 0, m, false);
    check(0, kInt32Max, m, true);
    assertFalse(minMax(3, 3, m, true));
    assertFalse(minMax(2, -5, m, true));
    assertFalse(minMax(kInt32Max, kInt32Min, m, true));
  }
  assertOptimized(minMax);
})();

// Non-strict comparisons (<=, >=, !>, !<) must NOT eliminate the bounds check
// at i === arr.length.
(function testNonStrictBoundaries() {
  function readLe(arr, i) {
    i = i & 0xff;
    if (i <= arr.length) return arr[i];
    return -1;
  }
  function readGe(arr, i) {
    i = i & 0xff;
    if (arr.length >= i) return arr[i];
    return -1;
  }
  function readNotGt(arr, i) {
    i = i & 0xff;
    if (i > arr.length) return -1;
    return arr[i];
  }
  function readNotLt(arr, i) {
    i = i & 0xff;
    if (arr.length < i) return -1;
    return arr[i];
  }

  const arr = [10, 20, 30];
  for (const fn of [readLe, readGe, readNotGt, readNotLt]) {
    %PrepareFunctionForOptimization(fn);
    assertEquals(10, fn(arr, 0));
    assertEquals(30, fn(arr, 2));
    assertEquals(-1, fn(arr, 5));
    %OptimizeFunctionOnNextCall(fn);
    assertEquals(20, fn(arr, 1));
    assertEquals(-1, fn(arr, 5));
    assertOptimized(fn);
    assertEquals(undefined, fn(arr, 3));
  }
})();

// UpdateJSArrayLength must not be eliminated at i === arr.length under
// non-strict guards or after a one-sided merge. Use non-COW arrays with spare
// capacity so the store lowers to UpdateJSArrayLength.
(function testUpdateJSArrayLength() {
  function makeArr() {
    const a = [];
    a.push(1);
    a.push(2);
    return a;
  }
  function growLe(arr, i, v) {
    i = i & 0xff;
    if (i <= arr.length) arr[i] = v;
    return arr.length;
  }
  function growGe(arr, i, v) {
    i = i & 0xff;
    if (arr.length >= i) arr[i] = v;
    return arr.length;
  }
  function growOneSided(arr, i, v, check) {
    i = i & 0xff;
    const len = arr.length;
    if (check) {
      if (i >= len) return len;
    }
    arr[i] = v;
    return arr.length;
  }

  for (const fn of [growLe, growGe]) {
    %PrepareFunctionForOptimization(fn);
    assertEquals(2, fn(makeArr(), 0, 9));
    assertEquals(3, fn(makeArr(), 2, 9));
    %OptimizeFunctionOnNextCall(fn);
    const a = makeArr();
    assertEquals(2, fn(a, 1, 8));
    assertOptimized(fn);
    assertEquals(3, fn(a, 2, 9));
    assertEquals(9, a[2]);
  }

  %PrepareFunctionForOptimization(growOneSided);
  assertEquals(2, growOneSided(makeArr(), 0, 9, true));
  assertEquals(2, growOneSided(makeArr(), 2, 9, true));
  assertEquals(3, growOneSided(makeArr(), 2, 9, false));
  %OptimizeFunctionOnNextCall(growOneSided);
  const b = makeArr();
  assertEquals(2, growOneSided(b, 0, 7, true));
  assertOptimized(growOneSided);
  assertEquals(3, growOneSided(b, 2, 9, false));
  assertEquals(9, b[2]);
})();

// A negative index satisfies signed i < arr.length, so the unsigned bounds
// check must stay intact.
(function testNegativeIndexDeopts() {
  function readSigned(arr, i, flag) {
    i = i | 0;
    if (arr.length > i) {
      if (flag) return arr[i];
    }
    return -1;
  }

  const arr = [10, 20, 30];
  %PrepareFunctionForOptimization(readSigned);
  assertEquals(10, readSigned(arr, 0, true));
  assertEquals(-1, readSigned(arr, 0, false));
  assertEquals(-1, readSigned(arr, 5, true));
  %OptimizeFunctionOnNextCall(readSigned);
  assertEquals(20, readSigned(arr, 1, true));
  assertOptimized(readSigned);
  assertEquals(undefined, readSigned(arr, -1, true));
})();

// A constraint holding on only one predecessor of a merge must be dropped.
(function testOneSidedMerge() {
  function readOneSided(arr, i, check) {
    i = i & 0xff;
    const len = arr.length;
    let tag = 0;
    if (check) {
      if (i >= len) return -1;
      tag = 1;
    } else {
      tag = 2;
    }
    return arr[i] === undefined ? -tag : arr[i] + tag;
  }

  const arr = [10, 20, 30];
  %PrepareFunctionForOptimization(readOneSided);
  assertEquals(11, readOneSided(arr, 0, true));
  assertEquals(22, readOneSided(arr, 1, false));
  assertEquals(-1, readOneSided(arr, 5, true));
  %OptimizeFunctionOnNextCall(readOneSided);
  assertEquals(11, readOneSided(arr, 0, true));
  assertEquals(22, readOneSided(arr, 1, false));
  assertEquals(-1, readOneSided(arr, 5, true));
  assertOptimized(readOneSided);
  assertEquals(-2, readOneSided(arr, 5, false));
})();

// A constraint holding on both predecessors (via different orientations) is
// preserved across the merge.
(function testBothSidedMerge() {
  function minBothSided(a, b, which) {
    a = a | 0;
    b = b | 0;
    let tag = 0;
    if (which) {
      if (a < b) {
        tag = 1;
      } else {
        return -1;
      }
    } else {
      if (b <= a) return -1;
      tag = 2;
    }
    return Math.min(a, b) + tag;
  }

  %PrepareFunctionForOptimization(minBothSided);
  assertEquals(2, minBothSided(1, 5, true));
  assertEquals(3, minBothSided(1, 5, false));
  assertEquals(-1, minBothSided(5, 1, true));
  assertEquals(-1, minBothSided(5, 5, false));
  %OptimizeFunctionOnNextCall(minBothSided);
  assertEquals(2, minBothSided(1, 5, true));
  assertEquals(3, minBothSided(1, 5, false));
  assertEquals(-4, minBothSided(-5, 2, true));
  assertEquals(-1, minBothSided(5, 1, true));
  assertEquals(-1, minBothSided(5, 5, false));
  assertOptimized(minBothSided);
})();

// Shrinking the array inside the guarded region must not reuse the stale
// length's constraint.
(function testArrayShrink() {
  function maybeShrink(arr, shrink) {
    if (shrink) arr.length = 0;
  }
  %NeverOptimizeFunction(maybeShrink);

  function readAfterCall(arr, i, shrink) {
    i = i & 0xff;
    if (arr.length > i) {
      maybeShrink(arr, shrink);
      return arr[i];
    }
    return -1;
  }

  const arr = [10, 20, 30];
  %PrepareFunctionForOptimization(readAfterCall);
  assertEquals(20, readAfterCall(arr, 1, false));
  assertEquals(-1, readAfterCall(arr, 5, false));
  %OptimizeFunctionOnNextCall(readAfterCall);
  assertEquals(20, readAfterCall(arr, 1, false));
  assertOptimized(readAfterCall);
  assertEquals(undefined, readAfterCall(arr, 1, true));
})();

// Exception handler reachable from both guarded and unguarded throwing sites
// (including a direct Throw control node and multiple throws in one block) must
// not keep the constraint.
(function testExceptionHandlerMerge() {
  function maybeThrow(shouldThrow) {
    if (shouldThrow) throw 1;
  }
  %NeverOptimizeFunction(maybeThrow);

  function minInCatch(a, b, throwInside1, throwInside2, throwAfter) {
    a = a | 0;
    b = b | 0;
    try {
      if (a < b) {
        maybeThrow(throwInside1);
        maybeThrow(throwInside2);
        return Math.min(a, b);
      }
      if (throwAfter) throw 2;
    } catch (e) {
      return Math.min(a, b);
    }
    return 0;
  }

  %PrepareFunctionForOptimization(minInCatch);
  assertEquals(1, minInCatch(1, 5, false, false, false));
  assertEquals(1, minInCatch(1, 5, true, false, false));
  assertEquals(1, minInCatch(1, 5, false, true, false));
  assertEquals(2, minInCatch(9, 2, false, false, true));
  %OptimizeFunctionOnNextCall(minInCatch);
  assertEquals(1, minInCatch(1, 5, false, false, false));
  assertEquals(1, minInCatch(1, 5, true, false, false));
  assertEquals(1, minInCatch(1, 5, false, true, false));
  assertEquals(2, minInCatch(9, 2, false, false, true));
  assertOptimized(minInCatch);
})();

// Resumable loop (generator): outer strict `<` guard before the loop header and
// array mutation while suspended across `yield` must stay sound.
(function testGeneratorLoop() {
  function* gen(arr, limit) {
    limit = limit | 0;
    if (limit < arr.length) {
      for (let i = 0; arr.length > i; i++) {
        yield i;
        yield arr[i];
      }
    }
  }

  %PrepareFunctionForOptimization(gen);
  assertEquals([0, 10, 1, 20, 2, 30], [...gen([10, 20, 30], 0)]);
  assertEquals([], [...gen([10], 5)]);
  %OptimizeFunctionOnNextCall(gen);
  assertEquals([0, 10, 1, 20, 2, 30], [...gen([10, 20, 30], 0)]);
  assertOptimized(gen);

  const arr = [10, 20, 30];
  const it = gen(arr, 0);
  assertEquals(0, it.next().value);
  arr.length = 0;
  assertEquals(undefined, it.next().value);
})();
