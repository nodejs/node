// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev

const INT32_MIN = -2147483648;
const INT32_MAX = 2147483647;

// 1. Dynamic Int32 edge cases (including signed comparison overflow boundaries).
(function TestDynamicInt32MinMax() {
  function min2(ta, i, j) {
    return Math.min(ta[i], ta[j]);
  }
  function max2(ta, i, j) {
    return Math.max(ta[i], ta[j]);
  }
  %PrepareFunctionForOptimization(min2);
  %PrepareFunctionForOptimization(max2);

  const vals = new Int32Array([
    INT32_MIN, INT32_MIN + 1, -1073741825, -1073741824, -256, -1, 0, 1, 255,
    256, 511, 512, 1073741823, 1073741824, INT32_MAX - 1, INT32_MAX,
  ]);

  min2(vals, 0, 1);
  max2(vals, 0, 1);
  %OptimizeMaglevOnNextCall(min2);
  %OptimizeMaglevOnNextCall(max2);

  for (let i = 0; i < vals.length; i++) {
    for (let j = 0; j < vals.length; j++) {
      const a = vals[i];
      const b = vals[j];
      assertEquals(a < b ? a : b, min2(vals, i, j));
      assertEquals(a > b ? a : b, max2(vals, i, j));
    }
  }
  assertTrue(isMaglevved(min2));
  assertTrue(isMaglevved(max2));
})();

// 2. Constant inputs on either side (including 0 and the Int32 limits) and
// identical inputs.
(function TestConstantAndIdenticalInputs() {
  function minConstLhs(ta) { return Math.min(255, ta[0]); }
  function minConstRhs(ta) { return Math.min(ta[0], 255); }
  function maxZeroLhs(ta) { return Math.max(0, ta[0]); }
  function maxZeroRhs(ta) { return Math.max(ta[0], 0); }
  function minZeroLhs(ta) { return Math.min(0, ta[0]); }
  function minZeroRhs(ta) { return Math.min(ta[0], 0); }
  function minSame(ta) { const x = ta[0]; return Math.min(x, x); }
  function maxSame(ta) { const x = ta[0]; return Math.max(x, x); }
  function minWithMaxInt(ta) { return Math.min(ta[0], INT32_MAX); }
  function minWithMinInt(ta) { return Math.min(ta[0], INT32_MIN); }
  function maxWithMinInt(ta) { return Math.max(ta[0], INT32_MIN); }
  function maxWithMaxInt(ta) { return Math.max(ta[0], INT32_MAX); }

  const fns = [
    minConstLhs, minConstRhs, maxZeroLhs, maxZeroRhs, minZeroLhs, minZeroRhs,
    minSame, maxSame, minWithMaxInt, minWithMinInt, maxWithMinInt,
    maxWithMaxInt,
  ];
  for (const fn of fns) %PrepareFunctionForOptimization(fn);

  const ta = new Int32Array([0]);
  for (const fn of fns) fn(ta);
  for (const fn of fns) %OptimizeMaglevOnNextCall(fn);

  for (const v of [INT32_MIN, -500, -1, 0, 1, 255, 256, 1000, INT32_MAX]) {
    ta[0] = v;
    assertEquals(v < 255 ? v : 255, minConstLhs(ta));
    assertEquals(v < 255 ? v : 255, minConstRhs(ta));
    assertEquals(v > 0 ? v : 0, maxZeroLhs(ta));
    assertEquals(v > 0 ? v : 0, maxZeroRhs(ta));
    assertEquals(v < 0 ? v : 0, minZeroLhs(ta));
    assertEquals(v < 0 ? v : 0, minZeroRhs(ta));
    assertEquals(v, minSame(ta));
    assertEquals(v, maxSame(ta));
    assertEquals(v, minWithMaxInt(ta));
    assertEquals(INT32_MIN, minWithMinInt(ta));
    assertEquals(v, maxWithMinInt(ta));
    assertEquals(INT32_MAX, maxWithMaxInt(ta));
  }
})();

// 3. Minus-zero and non-Int32 deoptimization / Float64 fallback semantics.
(function TestMinusZeroAndDeopt() {
  function minConstMinusZero(x) {
    return Math.min(-0, x | 0);
  }
  function maxConstMinusZero(x) {
    return Math.max(-0, x | 0);
  }
  %PrepareFunctionForOptimization(minConstMinusZero);
  %PrepareFunctionForOptimization(maxConstMinusZero);
  minConstMinusZero(0);
  maxConstMinusZero(0);
  %OptimizeMaglevOnNextCall(minConstMinusZero);
  %OptimizeMaglevOnNextCall(maxConstMinusZero);
  assertTrue(Object.is(-0, minConstMinusZero(0)));
  assertTrue(Object.is(+0, maxConstMinusZero(0)));
  assertEquals(-5, minConstMinusZero(-5));
  assertTrue(Object.is(-0, maxConstMinusZero(-5)));

  // Smi-feedback function receiving -0.0 or fractional double after tier-up.
  function minSmi(a, b) {
    return Math.min(a, b);
  }
  function maxSmi(a, b) {
    return Math.max(a, b);
  }
  %PrepareFunctionForOptimization(minSmi);
  %PrepareFunctionForOptimization(maxSmi);
  assertEquals(0, minSmi(0, 5));
  assertEquals(5, maxSmi(0, 5));
  %OptimizeMaglevOnNextCall(minSmi);
  %OptimizeMaglevOnNextCall(maxSmi);
  assertEquals(0, minSmi(0, 5));
  assertEquals(5, maxSmi(0, 5));
  // Passing -0 must deopt or take Float64 path and preserve -0 / +0 sign.
  assertTrue(Object.is(-0, minSmi(-0, 0)));
  assertTrue(Object.is(-0, minSmi(0, -0)));
  assertTrue(Object.is(+0, maxSmi(-0, 0)));
  assertTrue(Object.is(+0, maxSmi(0, -0)));
  assertEquals(1.5, minSmi(1.5, 2));
  assertEquals(2.5, maxSmi(2.5, 2));
  assertTrue(Number.isNaN(minSmi(NaN, 0)));
  assertTrue(Number.isNaN(maxSmi(0, NaN)));
})();

// 4. Nested Math.min / Math.max, multi-arg, SelectInt32 alternative propagation,
// commutative GVN, and loop-invariant hoisting across peeled loops.
(function TestNestedHoistedAndCommutativeGVN() {
  function clampChannels(out, frame, n) {
    for (let i = 0; i < n; ++i) {
      out[i * 4] = Math.min(frame, 255);
      out[i * 4 + 1] = Math.max(256, Math.min(511, frame)) - 256;
      out[i * 4 + 2] = Math.max(512, frame) - 512;
      out[i * 4 + 3] = 0xff;
    }
  }
  %PrepareFunctionForOptimization(clampChannels);

  const out = new Uint8Array(64);
  clampChannels(out, 100, 16);
  clampChannels(out, 300, 16);
  %OptimizeMaglevOnNextCall(clampChannels);

  for (const frame of [0, 100, 255, 256, 300, 511, 512, 600, 768]) {
    clampChannels(out, frame, 16);
    const expectedR = Math.min(frame, 255);
    const expectedG = Math.max(256, Math.min(511, frame)) - 256;
    const expectedB = (Math.max(512, frame) - 512) & 0xff;
    for (let i = 0; i < 16; ++i) {
      assertEquals(expectedR, out[i * 4]);
      assertEquals(expectedG, out[i * 4 + 1]);
      assertEquals(expectedB, out[i * 4 + 2]);
      assertEquals(255, out[i * 4 + 3]);
    }
  }
  assertTrue(isMaglevved(clampChannels));

  // Commutative GVN and multi-argument Int32 min/max.
  function commutativeAndMultiArg(ta) {
    const a = ta[0];
    const b = ta[1];
    const c = ta[2];
    const d = ta[3];
    const m1 = Math.min(a, b) - Math.min(b, a);
    const m2 = Math.max(a, b) - Math.max(b, a);
    return m1 + m2 + Math.min(a, b, c, d) + Math.max(a, b, c, d);
  }
  %PrepareFunctionForOptimization(commutativeAndMultiArg);
  const ta = new Int32Array([10, -20, 300, -4000]);
  assertEquals(-3700, commutativeAndMultiArg(ta));
  %OptimizeMaglevOnNextCall(commutativeAndMultiArg);
  assertEquals(-3700, commutativeAndMultiArg(ta));
  ta.set([INT32_MAX, 0, -1, INT32_MIN]);
  assertEquals(-1, commutativeAndMultiArg(ta));
})();

// 5. Range analysis folding (non-overlapping ranges and branch narrowing).
(function TestRangeFolding() {
  function rangeFold(x, y) {
    const u8 = x & 0xff;  // [0, 255]
    let r = Math.min(u8, 511) + Math.max(u8, -10);  // u8 + u8
    const a = x | 0;
    const b = y | 0;
    if (a < b) {
      r += Math.min(a, b) - Math.max(a, b);  // a - b
    }
    return r;
  }
  %PrepareFunctionForOptimization(rangeFold);
  assertEquals(20 + (10 - 30), rangeFold(10, 30));
  assertEquals(40, rangeFold(20, 10));
  %OptimizeMaglevOnNextCall(rangeFold);
  assertEquals(20 + (10 - 30), rangeFold(10, 30));
  assertEquals(40, rangeFold(20, 10));
  assertEquals(510 + (-1 - 100), rangeFold(-1, 100));
  assertTrue(isMaglevved(rangeFold));
})();

// 6. Constant 0 that also feeds other nodes, so it may sit in a register.
(function TestZeroUsedByOtherNodes() {
  function maxZero(ta) {
    ta[1] = 0;
    const m = Math.max(ta[0], 0);
    ta[2] = 0;
    return m;
  }
  function minZero(ta) {
    ta[1] = 0;
    const m = Math.min(ta[0], 0);
    ta[2] = 0;
    return m;
  }
  %PrepareFunctionForOptimization(maxZero);
  %PrepareFunctionForOptimization(minZero);

  const ta = new Int32Array(3);
  maxZero(ta);
  minZero(ta);
  %OptimizeMaglevOnNextCall(maxZero);
  %OptimizeMaglevOnNextCall(minZero);

  for (const v of [INT32_MIN, -500, -1, 0, 1, 1000, INT32_MAX]) {
    ta[0] = v;
    assertEquals(v > 0 ? v : 0, maxZero(ta));
    assertEquals(v < 0 ? v : 0, minZero(ta));
  }
  assertTrue(isMaglevved(maxZero));
  assertTrue(isMaglevved(minZero));
})();
