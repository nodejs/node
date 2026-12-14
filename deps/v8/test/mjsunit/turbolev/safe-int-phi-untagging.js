// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev
// Flags: --turbolev-truncated-int32-phis

// Bug 493787228: Ensure SafeInt truncations (Truncate*AsSafeIntToInt32) keep
// their AdditiveSafeInteger range check when fed by untagged Float64 or
// HoleyFloat64 phis, while pure Int32 phis can still untag to Int32.

const kSafeInt = 2 ** 32;
// 2**53 is outside AdditiveSafeInteger range and loses +1 in Float64:
//   Exact JS: (2**53 + 1) | 0 === 0
//   Wrongly truncated without the SafeInt check: (ToInt32(2**53) + 1) | 0 === 1
const kOutsideSafeInt = 2 ** 53;

const f64_arr = [kSafeInt + 1, kSafeInt + 2];
const f64_arr_big = [kOutsideSafeInt, kSafeInt + 2];
const holey_arr = [kSafeInt + 1, , kSafeInt + 2];
const holey_arr_big = [kOutsideSafeInt, , kSafeInt + 2];

function testFloat64Phi(cond, a, i, y) {
  let phi = cond ? a[i] : a[1];
  return (phi + y) | 0;
}

function testHoleyFloat64PhiHole(cond, a, i, y) {
  let phi = cond ? a[i] : a[2];
  return (phi + y) | 0;
}

function testHoleyFloat64PhiOutsideSafeInt(cond, a, i, y) {
  let phi = cond ? a[i] : a[2];
  return (phi + y) | 0;
}

function testInt32Phi(cond, a, b) {
  let phi = cond ? ((a + 1) | 0) : ((b + 2) | 0);
  return (phi + kSafeInt) | 0;
}

%PrepareFunctionForOptimization(testFloat64Phi);
assertEquals(2, testFloat64Phi(true, f64_arr, 0, 1));
assertEquals(3, testFloat64Phi(false, f64_arr, 0, 1));
assertEquals((kSafeInt + 2) | 0, testFloat64Phi(true, f64_arr, 0, kSafeInt + 1));
%OptimizeFunctionOnNextCall(testFloat64Phi);
assertEquals(2, testFloat64Phi(true, f64_arr, 0, 1));
assertEquals(3, testFloat64Phi(false, f64_arr, 0, 1));
assertOptimized(testFloat64Phi);
assertEquals(0, testFloat64Phi(true, f64_arr_big, 0, 1));
// additive_safe_int_feedback is only enabled on 64-bit architectures; on
// 32-bit builds the addition uses Float64 and does not deopt on 2**53.
if (%Is64Bit()) {
  assertUnoptimized(testFloat64Phi);
}

%PrepareFunctionForOptimization(testHoleyFloat64PhiHole);
assertEquals(2, testHoleyFloat64PhiHole(true, holey_arr, 0, 1));
assertEquals(3, testHoleyFloat64PhiHole(false, holey_arr, 0, 1));
assertEquals(2, testHoleyFloat64PhiHole(true, holey_arr, 0, kSafeInt + 1));
%OptimizeFunctionOnNextCall(testHoleyFloat64PhiHole);
assertEquals(2, testHoleyFloat64PhiHole(true, holey_arr, 0, 1));
assertEquals(3, testHoleyFloat64PhiHole(false, holey_arr, 0, 1));
assertOptimized(testHoleyFloat64PhiHole);
// The hole (undefined) is not a SafeInt; must deopt and return 0 (NaN | 0).
assertEquals(0, testHoleyFloat64PhiHole(true, holey_arr, 1, 1));
if (%Is64Bit()) {
  assertUnoptimized(testHoleyFloat64PhiHole);
}

%PrepareFunctionForOptimization(testHoleyFloat64PhiOutsideSafeInt);
assertEquals(2, testHoleyFloat64PhiOutsideSafeInt(true, holey_arr, 0, 1));
assertEquals(3, testHoleyFloat64PhiOutsideSafeInt(false, holey_arr, 0, 1));
assertEquals(
    2, testHoleyFloat64PhiOutsideSafeInt(true, holey_arr, 0, kSafeInt + 1));
%OptimizeFunctionOnNextCall(testHoleyFloat64PhiOutsideSafeInt);
assertEquals(2, testHoleyFloat64PhiOutsideSafeInt(true, holey_arr, 0, 1));
assertEquals(3, testHoleyFloat64PhiOutsideSafeInt(false, holey_arr, 0, 1));
assertOptimized(testHoleyFloat64PhiOutsideSafeInt);
assertEquals(0, testHoleyFloat64PhiOutsideSafeInt(true, holey_arr_big, 0, 1));
if (%Is64Bit()) {
  assertUnoptimized(testHoleyFloat64PhiOutsideSafeInt);
}

%PrepareFunctionForOptimization(testInt32Phi);
assertEquals(2, testInt32Phi(true, 1, 2));
assertEquals(4, testInt32Phi(false, 1, 2));
%OptimizeFunctionOnNextCall(testInt32Phi);
assertEquals(2, testInt32Phi(true, 1, 2));
assertEquals(4, testInt32Phi(false, 1, 2));
assertOptimized(testInt32Phi);
