// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax --turbolev --maglev-range-verification

function sink(x) {
  return x;
}
%NeverOptimizeFunction(sink);

// TruncateFloat64ToInt32 preserves a bounded Int32 range when the Float64
// value is also stored to a Float64Array so it stays in Float64 representation.
(function testFloat64Bounded() {
  const u8 = new Uint8Array([0, 7, 255]);
  const f64out = new Float64Array(1);

  function truncBoundedPhi(cond, i) {
    const d = cond ? u8[i] + 0x40000000 : 1;
    f64out[0] = d;
    return d | 0;
  }

  %PrepareFunctionForOptimization(truncBoundedPhi);
  assertEquals(0x40000000, truncBoundedPhi(true, 0));
  assertEquals(1, truncBoundedPhi(false, 0));
  %OptimizeFunctionOnNextCall(truncBoundedPhi);
  assertEquals(0x40000000, truncBoundedPhi(true, 0));
  assertEquals(0x40000007, truncBoundedPhi(true, 1));
  assertEquals(0x400000ff, truncBoundedPhi(true, 2));
  assertEquals(1, truncBoundedPhi(false, 0));
  assertEquals(1, f64out[0]);
  assertOptimized(truncBoundedPhi);

  function truncBoundedArith(i) {
    const d = (u8[i] + 0x40000000) + 0x40000000 - 0x40000000;
    f64out[0] = d;
    return d | 0;
  }

  %PrepareFunctionForOptimization(truncBoundedArith);
  assertEquals(0x40000000, truncBoundedArith(0));
  assertEquals(0x40000007, truncBoundedArith(1));
  %OptimizeFunctionOnNextCall(truncBoundedArith);
  assertEquals(0x40000000, truncBoundedArith(0));
  assertEquals(0x40000007, truncBoundedArith(1));
  assertEquals(0x400000ff, truncBoundedArith(2));
  assertEquals(0x400000ff, f64out[0]);
  assertOptimized(truncBoundedArith);
})();

// TruncateFloat64ToInt32 on a [0, UINT32_MAX] Float64 value must widen to
// Int32 because values > INT32_MAX wrap to negative integers.
(function testFloat64WrappingUint32() {
  const u32 = new Uint32Array([0, 5, 0x80000000, 0xffffffff]);
  function truncUint32(cond, i) {
    const v = cond ? u32[i] : 1;
    sink(v);
    const t = v | 0;
    return t < 0 ? -1 : t;
  }

  %PrepareFunctionForOptimization(truncUint32);
  assertEquals(0, truncUint32(true, 0));
  assertEquals(5, truncUint32(true, 1));
  assertEquals(1, truncUint32(false, 0));
  assertEquals(-1, truncUint32(true, 3));
  %OptimizeFunctionOnNextCall(truncUint32);
  assertEquals(0, truncUint32(true, 0));
  assertEquals(5, truncUint32(true, 1));
  assertEquals(1, truncUint32(false, 0));
  assertEquals(-1, truncUint32(true, 2));
  assertEquals(-1, truncUint32(true, 3));
  assertOptimized(truncUint32);

  function truncFloatAdd(v, asFloat) {
    const d = (v >>> 0) + 0;
    if (asFloat) return d;
    const t = d | 0;
    return t < 0 ? -1 : t;
  }

  %PrepareFunctionForOptimization(truncFloatAdd);
  assertEquals(0xffffffff, truncFloatAdd(-1, true));
  assertEquals(0, truncFloatAdd(0, false));
  assertEquals(-1, truncFloatAdd(-1, false));
  %OptimizeFunctionOnNextCall(truncFloatAdd);
  assertEquals(0xffffffff, truncFloatAdd(-1, true));
  assertEquals(0, truncFloatAdd(0, false));
  assertEquals(5, truncFloatAdd(5, false));
  assertEquals(-1, truncFloatAdd(0x80000000, false));
  assertEquals(-1, truncFloatAdd(-1, false));
  assertOptimized(truncFloatAdd);
})();

// TruncateFloat64ToInt32 on fractional, NaN, +/-Infinity, -0.0, and
// out-of-range doubles.
(function testFloat64SpecialValues() {
  const f64 = new Float64Array([
    0, -0.0, 1.9, -1.9, NaN, Infinity, -Infinity,
    0x80000000, 0xffffffff, 0x100000000, -0x80000001,
  ]);
  const expected = [
    0, 0, 1, -1, 0, 0, 0, -0x80000000, -1, 0, 0x7fffffff,
  ];
  function truncF64(i) {
    return f64[i] | 0;
  }

  %PrepareFunctionForOptimization(truncF64);
  assertEquals(1, truncF64(2));
  assertEquals(0, truncF64(4));
  %OptimizeFunctionOnNextCall(truncF64);
  for (let i = 0; i < f64.length; i++) {
    assertEquals(expected[i], truncF64(i));
  }
  assertOptimized(truncF64);
})();

// TruncateHoleyFloat64ToInt32 on holey double arrays (holes, NaN, fractional,
// wrapping values) and HoleyFloat64 phis mixing bounded/Uint32 values with
// holes or undefined.
(function testHoleyFloat64() {
  const holey = [1.5, , -2.9, NaN, 0x80000000, 0xffffffff];
  const u8 = new Uint8Array([3, 200]);
  const u32 = new Uint32Array([0, 0x80000000, 0xffffffff]);

  function truncHoley(i) {
    return holey[i] | 0;
  }
  %PrepareFunctionForOptimization(truncHoley);
  assertEquals(1, truncHoley(0));
  assertEquals(0, truncHoley(1));
  %OptimizeFunctionOnNextCall(truncHoley);
  assertEquals(1, truncHoley(0));
  assertEquals(0, truncHoley(1));
  assertEquals(-2, truncHoley(2));
  assertEquals(0, truncHoley(3));
  assertEquals(-0x80000000, truncHoley(4));
  assertEquals(-1, truncHoley(5));
  assertOptimized(truncHoley);

  function truncHoleyPhi(cond, i, j) {
    const v = cond ? u8[i] : holey[j];
    return v | 0;
  }
  %PrepareFunctionForOptimization(truncHoleyPhi);
  assertEquals(3, truncHoleyPhi(true, 0, 0));
  assertEquals(0, truncHoleyPhi(false, 0, 1));
  assertEquals(1, truncHoleyPhi(false, 0, 0));
  %OptimizeFunctionOnNextCall(truncHoleyPhi);
  assertEquals(200, truncHoleyPhi(true, 1, 0));
  assertEquals(0, truncHoleyPhi(false, 0, 1));
  assertEquals(-2, truncHoleyPhi(false, 0, 2));
  assertEquals(-0x80000000, truncHoleyPhi(false, 0, 4));
  assertOptimized(truncHoleyPhi);

  function truncHoleyUndef(cond, i) {
    const v = cond ? u32[i] : undefined;
    const t = v | 0;
    return t < 0 ? -1 : t;
  }
  %PrepareFunctionForOptimization(truncHoleyUndef);
  assertEquals(0, truncHoleyUndef(true, 0));
  assertEquals(0, truncHoleyUndef(false, 0));
  assertEquals(-1, truncHoleyUndef(true, 2));
  %OptimizeFunctionOnNextCall(truncHoleyUndef);
  assertEquals(0, truncHoleyUndef(true, 0));
  assertEquals(-1, truncHoleyUndef(true, 1));
  assertEquals(-1, truncHoleyUndef(true, 2));
  assertEquals(0, truncHoleyUndef(false, 0));
  assertOptimized(truncHoleyUndef);
})();
