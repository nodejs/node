// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev --maglev-truncation

const kSmiMax = 0x3fffffff;
const kInt32Max = 0x7fffffff;

// Int32BitwiseNot preserves truncation and triggers the truncation pass on its
// own (no bitwise binary op in `notAdd` / `doubleNotAdd` / `notMulMinusZero`).
(function testBitwiseNot() {
  function notAdd(a, b, c) {
    return ~(a + b + c);
  }
  %PrepareFunctionForOptimization(notAdd);
  notAdd(1, 2, 3);
  notAdd(4, 5, 6);
  %OptimizeMaglevOnNextCall(notAdd);
  assertEquals(~(3 * kSmiMax), notAdd(kSmiMax, kSmiMax, kSmiMax));
  assertMaglevved(notAdd);

  function doubleNotAdd(a, b, c) {
    return ~~(a + b + c);
  }
  %PrepareFunctionForOptimization(doubleNotAdd);
  doubleNotAdd(1, 2, 3);
  doubleNotAdd(4, 5, 6);
  %OptimizeMaglevOnNextCall(doubleNotAdd);
  assertEquals((3 * kSmiMax) | 0, doubleNotAdd(kSmiMax, kSmiMax, kSmiMax));
  assertMaglevved(doubleNotAdd);

  function notMulMinusZero(a) {
    return ~(a * -1);
  }
  %PrepareFunctionForOptimization(notMulMinusZero);
  notMulMinusZero(1);
  notMulMinusZero(2);
  %OptimizeMaglevOnNextCall(notMulMinusZero);
  assertEquals(-1, notMulMinusZero(0));
  assertMaglevved(notMulMinusZero);

  function notMulOverflow(x, y) {
    return ~((x & 0x3ffff) * (y & 0x3ffff));
  }
  %PrepareFunctionForOptimization(notMulOverflow);
  notMulOverflow(3, 5);
  notMulOverflow(100, 200);
  %OptimizeMaglevOnNextCall(notMulOverflow);
  assertEquals(~(0x3ffff * 0x3ffff), notMulOverflow(0x3ffff, 0x3ffff));
  assertMaglevved(notMulOverflow);

  function notMulBeyondSafeInt(x, y) {
    return ~((x & 0x0fffffff) * (y & 0x0fffffff));
  }
  %PrepareFunctionForOptimization(notMulBeyondSafeInt);
  notMulBeyondSafeInt(1234, 5678);
  notMulBeyondSafeInt(4321, 8765);
  %OptimizeMaglevOnNextCall(notMulBeyondSafeInt);
  assertEquals(~(0x0fffffff * 0x0fffffff),
               notMulBeyondSafeInt(0x0fffffff, 0x0fffffff));

  function notObserved(a, b) {
    let s = (a | 0) + (b | 0);
    return [~s, s];
  }
  %PrepareFunctionForOptimization(notObserved);
  notObserved(1.5, 2.5);
  notObserved(3.5, 4.5);
  %OptimizeMaglevOnNextCall(notObserved);
  assertEquals([kInt32Max, 0x80000000], notObserved(kInt32Max, 1));
})();

// Int32CountLeadingZeros (Math.clz32). Do not assertMaglevved because
// TryReduceMathClz32 is gated on CpuOperation::kMathClz32 (e.g. LZCNT/ARMv8).
(function testCountLeadingZeros() {
  function clzAdd(a, b, c) {
    return Math.clz32(a + b + c);
  }
  %PrepareFunctionForOptimization(clzAdd);
  clzAdd(1, 2, 3);
  clzAdd(4, 5, 6);
  %OptimizeMaglevOnNextCall(clzAdd);
  assertEquals(0, clzAdd(kSmiMax, kSmiMax, kSmiMax));
  assertEquals(0, clzAdd(kSmiMax, kSmiMax, 2));

  function clzWrapToZero(a, b) {
    return Math.clz32(((a | 0) << 1) + ((b | 0) << 1) + 4);
  }
  %PrepareFunctionForOptimization(clzWrapToZero);
  clzWrapToZero(1, 2);
  clzWrapToZero(3, 4);
  %OptimizeMaglevOnNextCall(clzWrapToZero);
  assertEquals(32, clzWrapToZero(kSmiMax, kSmiMax));

  function clzUnderflow(a, b) {
    return Math.clz32(((a | 0) << 1) - (b | 0));
  }
  %PrepareFunctionForOptimization(clzUnderflow);
  clzUnderflow(5, 1);
  clzUnderflow(6, 2);
  %OptimizeMaglevOnNextCall(clzUnderflow);
  assertEquals(1, clzUnderflow(-0x40000000, 1));

  function clzMulBeyondSafeInt(x, y) {
    return Math.clz32((x & 0x0fffffff) * (y & 0x0fffffff));
  }
  %PrepareFunctionForOptimization(clzMulBeyondSafeInt);
  clzMulBeyondSafeInt(1234, 5678);
  clzMulBeyondSafeInt(4321, 8765);
  %OptimizeMaglevOnNextCall(clzMulBeyondSafeInt);
  assertEquals(Math.clz32(0x08000001 * 0x07ffffff),
               clzMulBeyondSafeInt(0x08000001, 0x07ffffff));
})();

// BranchIfInt32BitwiseAndNonZero (fused `if ((x) & mask)`).
(function testBranchIfBitwiseAndNonZero() {
  function branchAndLow(a, b) {
    if (((a | 0) + (b | 0)) & 1) return 1;
    return 0;
  }
  %PrepareFunctionForOptimization(branchAndLow);
  branchAndLow(1.5, 2.5);
  branchAndLow(2.5, 2.5);
  %OptimizeMaglevOnNextCall(branchAndLow);
  assertEquals(0, branchAndLow(kInt32Max, 1));
  assertEquals(1, branchAndLow(kInt32Max, 2));
  assertMaglevved(branchAndLow);

  function branchAndSign(a, b) {
    if (((a | 0) + (b | 0)) & -0x80000000) return 1;
    return 0;
  }
  %PrepareFunctionForOptimization(branchAndSign);
  branchAndSign(1.5, 2.5);
  branchAndSign(-5.5, 1.5);
  %OptimizeMaglevOnNextCall(branchAndSign);
  assertEquals(1, branchAndSign(kInt32Max, 1));
  assertEquals(0, branchAndSign(kInt32Max, 0));
  assertMaglevved(branchAndSign);

  function branchAndObserved(a, b) {
    let s = (a | 0) + (b | 0);
    if (s & 1) return s;
    return s + 0.5;
  }
  %PrepareFunctionForOptimization(branchAndObserved);
  branchAndObserved(1.5, 2.5);
  branchAndObserved(2.5, 2.5);
  %OptimizeMaglevOnNextCall(branchAndObserved);
  assertEquals(0x80000000 + 0.5, branchAndObserved(kInt32Max, 1));
})();
