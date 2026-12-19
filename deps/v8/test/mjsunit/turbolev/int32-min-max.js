// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbofan

const INT32_MIN = -2147483648;
const INT32_MAX = 2147483647;

(function TestTurbolevInt32MinMax() {
  function min2(ta, i, j) {
    return Math.min(ta[i], ta[j]);
  }
  function max2(ta, i, j) {
    return Math.max(ta[i], ta[j]);
  }
  function minConst(ta, i) {
    return Math.min(255, ta[i]);
  }
  function maxConst(ta, i) {
    return Math.max(0, ta[i]);
  }
  %PrepareFunctionForOptimization(min2);
  %PrepareFunctionForOptimization(max2);
  %PrepareFunctionForOptimization(minConst);
  %PrepareFunctionForOptimization(maxConst);

  const vals = new Int32Array([
    INT32_MIN, INT32_MIN + 1, -1073741825, -1073741824, -256, -1, 0, 1, 255,
    256, 511, 512, 1073741823, 1073741824, INT32_MAX - 1, INT32_MAX,
  ]);

  min2(vals, 0, 1);
  max2(vals, 0, 1);
  minConst(vals, 0);
  maxConst(vals, 0);
  %OptimizeFunctionOnNextCall(min2);
  %OptimizeFunctionOnNextCall(max2);
  %OptimizeFunctionOnNextCall(minConst);
  %OptimizeFunctionOnNextCall(maxConst);

  for (let i = 0; i < vals.length; i++) {
    const a = vals[i];
    assertEquals(a < 255 ? a : 255, minConst(vals, i));
    assertEquals(a > 0 ? a : 0, maxConst(vals, i));
    for (let j = 0; j < vals.length; j++) {
      const b = vals[j];
      assertEquals(a < b ? a : b, min2(vals, i, j));
      assertEquals(a > b ? a : b, max2(vals, i, j));
    }
  }
  assertOptimized(min2);
  assertOptimized(max2);
  assertOptimized(minConst);
  assertOptimized(maxConst);
})();

(function TestTurbolevNestedClampAndMinusZero() {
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
  %OptimizeFunctionOnNextCall(clampChannels);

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
  assertOptimized(clampChannels);

  function minSmi(a, b) { return Math.min(a, b); }
  function maxSmi(a, b) { return Math.max(a, b); }
  %PrepareFunctionForOptimization(minSmi);
  %PrepareFunctionForOptimization(maxSmi);
  assertEquals(0, minSmi(0, 5));
  assertEquals(5, maxSmi(0, 5));
  %OptimizeFunctionOnNextCall(minSmi);
  %OptimizeFunctionOnNextCall(maxSmi);
  assertEquals(0, minSmi(0, 5));
  assertEquals(5, maxSmi(0, 5));
  assertTrue(Object.is(-0, minSmi(-0, 0)));
  assertTrue(Object.is(+0, maxSmi(-0, 0)));
})();
