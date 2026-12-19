// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax --turbolev --no-turbolev-untagged-phis
// Flags: --maglev-range-verification

function sink(x) {
  return x;
}
%NeverOptimizeFunction(sink);

// Conditional loop phi keeps TruncateCheckedNumberOrOddballToInt32 alive with
// input range [0, UINT32_MAX]. Truncating wraps values > INT32_MAX to negative
// integers instead of deopting, so range analysis must widen to Int32 rather
// than intersecting to [0, INT32_MAX].
(function testCheckedWrappingUint32() {
  const u32 = new Uint32Array([0, 5, 0x80000000, 0xffffffff]);
  function truncLoopU32(n, c, u, idx) {
    let v = 0;
    let r = 0;
    let neg = 0;
    for (let i = 0; i < n; i++) {
      if (c) {
        r = v | 0;
        neg = r < 0 ? 1 : 0;
      }
      if (u) v = u32[idx];
    }
    return neg ? r : r + 1;
  }

  %PrepareFunctionForOptimization(truncLoopU32);
  assertEquals(1, truncLoopU32(2, true, true, 0));
  assertEquals(6, truncLoopU32(2, true, true, 1));
  assertEquals(-0x80000000, truncLoopU32(2, true, true, 2));
  assertEquals(1, truncLoopU32(2, false, false, 0));
  %OptimizeFunctionOnNextCall(truncLoopU32);
  assertEquals(1, truncLoopU32(2, true, true, 0));
  assertEquals(6, truncLoopU32(2, true, true, 1));
  assertEquals(-0x80000000, truncLoopU32(2, true, true, 2));
  assertEquals(-1, truncLoopU32(2, true, true, 3));
  assertEquals(1, truncLoopU32(2, true, false, 2));
  assertOptimized(truncLoopU32);
})();

// Conditional loop phi with a bounded non-Smi Int32 range
// ([0, 0x400000ff]) preserves its range across
// TruncateCheckedNumberOrOddballToInt32.
(function testCheckedBoundedInt32() {
  const u8 = new Uint8Array([0, 7, 255]);
  function truncLoopBounded(n, c, u, idx) {
    let v = 0;
    let r = 0;
    for (let i = 0; i < n; i++) {
      if (c) r = v | 0;
      if (u) v = u8[idx] + 0x40000000;
    }
    return r;
  }

  %PrepareFunctionForOptimization(truncLoopBounded);
  assertEquals(0x40000000, truncLoopBounded(2, true, true, 0));
  assertEquals(0x40000007, truncLoopBounded(2, true, true, 1));
  assertEquals(0, truncLoopBounded(2, false, false, 0));
  %OptimizeFunctionOnNextCall(truncLoopBounded);
  assertEquals(0x40000000, truncLoopBounded(2, true, true, 0));
  assertEquals(0x40000007, truncLoopBounded(2, true, true, 1));
  assertEquals(0x400000ff, truncLoopBounded(2, true, true, 2));
  assertEquals(0, truncLoopBounded(2, true, false, 2));
  assertOptimized(truncLoopBounded);
})();

// TruncateUnsafeNumberOrOddballToInt32 on known-Number tagged phis with both
// bounded Int32 and wrapping [0, UINT32_MAX] ranges.
(function testUnsafeBoundedAndWrapping() {
  const u8 = new Uint8Array([0, 7, 255]);
  function truncUnsafeBounded(cond, i) {
    const v = cond ? u8[i] + 0x40000000 : 1;
    sink(v);
    return v | 0;
  }

  %PrepareFunctionForOptimization(truncUnsafeBounded);
  assertEquals(0x40000000, truncUnsafeBounded(true, 0));
  assertEquals(1, truncUnsafeBounded(false, 0));
  %OptimizeFunctionOnNextCall(truncUnsafeBounded);
  assertEquals(0x40000000, truncUnsafeBounded(true, 0));
  assertEquals(0x40000007, truncUnsafeBounded(true, 1));
  assertEquals(0x400000ff, truncUnsafeBounded(true, 2));
  assertEquals(1, truncUnsafeBounded(false, 0));
  assertOptimized(truncUnsafeBounded);

  const u32 = new Uint32Array([0, 5, 0x80000000, 0xffffffff]);
  function truncUnsafeUint32(cond, i) {
    const v = cond ? u32[i] : 1;
    sink(v);
    const t = v | 0;
    return t < 0 ? -1 : t;
  }

  %PrepareFunctionForOptimization(truncUnsafeUint32);
  assertEquals(0, truncUnsafeUint32(true, 0));
  assertEquals(5, truncUnsafeUint32(true, 1));
  assertEquals(1, truncUnsafeUint32(false, 0));
  assertEquals(-1, truncUnsafeUint32(true, 3));
  %OptimizeFunctionOnNextCall(truncUnsafeUint32);
  assertEquals(0, truncUnsafeUint32(true, 0));
  assertEquals(5, truncUnsafeUint32(true, 1));
  assertEquals(1, truncUnsafeUint32(false, 0));
  assertEquals(-1, truncUnsafeUint32(true, 2));
  assertEquals(-1, truncUnsafeUint32(true, 3));
  assertOptimized(truncUnsafeUint32);
})();

// Out-of-range doubles, fractional doubles, NaN, +/-Infinity, and oddballs.
(function testOddballsAndDoubles() {
  function trunc(x) {
    return x | 0;
  }

  %PrepareFunctionForOptimization(trunc);
  assertEquals(1, trunc(true));
  assertEquals(0, trunc(undefined));
  assertEquals(0, trunc(null));
  assertEquals(1, trunc(1.9));
  %OptimizeFunctionOnNextCall(trunc);
  assertEquals(1, trunc(true));
  assertEquals(0, trunc(false));
  assertEquals(0, trunc(undefined));
  assertEquals(0, trunc(null));
  assertEquals(0, trunc(NaN));
  assertEquals(0, trunc(Infinity));
  assertEquals(0, trunc(-Infinity));
  assertEquals(0, trunc(-0.0));
  assertEquals(1, trunc(1.9));
  assertEquals(-1, trunc(-1.9));
  assertEquals(-1, trunc(0xffffffff));
  assertEquals(-0x80000000, trunc(0x80000000));
  assertEquals(0, trunc(0x100000000));
  assertEquals(0x7fffffff, trunc(-0x80000001));
  assertOptimized(trunc);
})();

// Loop-carried tagged phi starting at [7, 7] and widening to a wrapping
// Uint32 or oddball on subsequent iterations must widen to Int32.
(function testLoopPhiWidening() {
  function loopTrunc(n, next) {
    let v = 7;
    let last = 0;
    for (let i = 0; i < n; i++) {
      last = v | 0;
      v = i === 0 ? 7 : next;
    }
    return last;
  }

  %PrepareFunctionForOptimization(loopTrunc);
  assertEquals(7, loopTrunc(1, undefined));
  assertEquals(7, loopTrunc(2, undefined));
  assertEquals(0, loopTrunc(3, undefined));
  assertEquals(-1, loopTrunc(3, 0xffffffff));
  %OptimizeFunctionOnNextCall(loopTrunc);
  assertEquals(7, loopTrunc(1, undefined));
  assertEquals(7, loopTrunc(2, undefined));
  assertEquals(0, loopTrunc(3, undefined));
  assertEquals(1, loopTrunc(3, true));
  assertEquals(-1, loopTrunc(3, 0xffffffff));
  assertEquals(-0x80000000, loopTrunc(3, 0x80000000));
  assertOptimized(loopTrunc);
})();
