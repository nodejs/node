// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev

// Exercise UseRepresentation::kAnyUntagged hints recorded by
// RecomputePhiUseHintsProcessor::UsesAnyUntaggedRepresentation.

const f64_arr = [1.5, 2.5, 0.0];
const f64_idx_arr = [1.0, 2.0, 0.5];
const target_arr = [10, 20, 30, 40];
const holey_input = [1.5, , 3.5];
const holey_double_out = [1.5, , 2.5];
const u8c = new Uint8ClampedArray(4);

// CheckedObjectToIndex with a Float64 phi -> untags to Float64 and rewrites to
// CheckedFloat64ToIndex.
function testCheckedObjectToIndex(cond, a, i) {
  let phi = cond ? a[i] : a[1];
  return target_arr[phi];
}

// CheckedNumberOrOddballToUint8Clamped with a pure-Int32 phi -> stays Int32
// instead of widening to Float64.
function testUint8ClampedInt32Phi(cond, a, b) {
  let phi = cond ? ((a + 1) | 0) : ((b + 2) | 0);
  u8c[0] = phi;
  return u8c[0];
}

// {Checked,Unsafe}NumberOrOddballToHoleyFloat64 with a HoleyFloat64 phi ->
// untags to HoleyFloat64.
function testNumberOrOddballToHoleyFloat64(cond, arr, i, out) {
  let phi = cond ? arr[i] : 2.5;
  out[1] = phi;
  return out[1];
}

// {Checked,Unsafe}NumberOrOddballToFloat64 with a HoleyFloat64 phi -> untags
// to HoleyFloat64 instead of staying tagged.
function testNumberOrOddballToFloat64(cond, arr, i) {
  let phi = cond ? arr[i] : 2.5;
  return phi + 1.5;
}

// BranchIfToBooleanTrue with a Float64 phi -> untags to Float64 instead of
// staying tagged.
function testBranchIfToBooleanTrue(cond, a, i) {
  let phi = cond ? a[i] : a[2];
  if (phi) return 1;
  return 2;
}

// ToBoolean (!!) with a Float64 phi -> untags to Float64 instead of staying
// tagged.
function testToBoolean(cond, a, i) {
  let phi = cond ? a[i] : a[2];
  return !!phi;
}

// ToBooleanLogicalNot (!) with a Float64 phi -> untags to Float64 instead of
// staying tagged.
function testToBooleanLogicalNot(cond, a, i) {
  let phi = cond ? a[i] : a[2];
  return !phi;
}

// CheckNumber (via unary `+` with Number feedback) with a HoleyFloat64 phi ->
// untags to HoleyFloat64 and lowers CheckNumber to
// CheckHoleyFloat64NotHoleOrUndefined.
function testCheckNumber(cond, arr, i) {
  let phi = cond ? arr[i] : 2.5;
  return (+phi) + 0.5;
}

%PrepareFunctionForOptimization(testCheckedObjectToIndex);
assertEquals(20, testCheckedObjectToIndex(true, f64_idx_arr, 0));
assertEquals(30, testCheckedObjectToIndex(false, f64_idx_arr, 0));
%OptimizeFunctionOnNextCall(testCheckedObjectToIndex);
assertEquals(20, testCheckedObjectToIndex(true, f64_idx_arr, 0));
assertEquals(30, testCheckedObjectToIndex(false, f64_idx_arr, 0));
assertOptimized(testCheckedObjectToIndex);

%PrepareFunctionForOptimization(testUint8ClampedInt32Phi);
assertEquals(2, testUint8ClampedInt32Phi(true, 1, 2));
assertEquals(255, testUint8ClampedInt32Phi(false, 1, 300));
%OptimizeFunctionOnNextCall(testUint8ClampedInt32Phi);
assertEquals(2, testUint8ClampedInt32Phi(true, 1, 2));
assertEquals(0, testUint8ClampedInt32Phi(true, -5, 2));
assertEquals(255, testUint8ClampedInt32Phi(false, 1, 300));
assertOptimized(testUint8ClampedInt32Phi);

%PrepareFunctionForOptimization(testNumberOrOddballToHoleyFloat64);
assertEquals(
    1.5, testNumberOrOddballToHoleyFloat64(true, holey_input, 0, holey_double_out));
assertEquals(
    2.5,
    testNumberOrOddballToHoleyFloat64(false, holey_input, 0, holey_double_out));
assertEquals(
    undefined,
    testNumberOrOddballToHoleyFloat64(true, holey_input, 1, holey_double_out));
%OptimizeFunctionOnNextCall(testNumberOrOddballToHoleyFloat64);
assertEquals(
    1.5, testNumberOrOddballToHoleyFloat64(true, holey_input, 0, holey_double_out));
assertEquals(
    2.5,
    testNumberOrOddballToHoleyFloat64(false, holey_input, 0, holey_double_out));
assertEquals(
    undefined,
    testNumberOrOddballToHoleyFloat64(true, holey_input, 1, holey_double_out));
assertOptimized(testNumberOrOddballToHoleyFloat64);

%PrepareFunctionForOptimization(testNumberOrOddballToFloat64);
assertEquals(3.0, testNumberOrOddballToFloat64(true, holey_input, 0));
assertEquals(4.0, testNumberOrOddballToFloat64(false, holey_input, 0));
assertTrue(Number.isNaN(testNumberOrOddballToFloat64(true, holey_input, 1)));
%OptimizeFunctionOnNextCall(testNumberOrOddballToFloat64);
assertEquals(3.0, testNumberOrOddballToFloat64(true, holey_input, 0));
assertEquals(4.0, testNumberOrOddballToFloat64(false, holey_input, 0));
assertTrue(Number.isNaN(testNumberOrOddballToFloat64(true, holey_input, 1)));
assertOptimized(testNumberOrOddballToFloat64);

%PrepareFunctionForOptimization(testBranchIfToBooleanTrue);
assertEquals(1, testBranchIfToBooleanTrue(true, f64_arr, 0));
assertEquals(2, testBranchIfToBooleanTrue(false, f64_arr, 0));
%OptimizeFunctionOnNextCall(testBranchIfToBooleanTrue);
assertEquals(1, testBranchIfToBooleanTrue(true, f64_arr, 0));
assertEquals(2, testBranchIfToBooleanTrue(false, f64_arr, 0));
assertEquals(2, testBranchIfToBooleanTrue(true, f64_arr, 2));
assertOptimized(testBranchIfToBooleanTrue);

%PrepareFunctionForOptimization(testToBoolean);
assertTrue(testToBoolean(true, f64_arr, 0));
assertFalse(testToBoolean(false, f64_arr, 0));
%OptimizeFunctionOnNextCall(testToBoolean);
assertTrue(testToBoolean(true, f64_arr, 0));
assertFalse(testToBoolean(false, f64_arr, 0));
assertFalse(testToBoolean(true, f64_arr, 2));
assertOptimized(testToBoolean);

%PrepareFunctionForOptimization(testToBooleanLogicalNot);
assertFalse(testToBooleanLogicalNot(true, f64_arr, 0));
assertTrue(testToBooleanLogicalNot(false, f64_arr, 0));
%OptimizeFunctionOnNextCall(testToBooleanLogicalNot);
assertFalse(testToBooleanLogicalNot(true, f64_arr, 0));
assertTrue(testToBooleanLogicalNot(false, f64_arr, 0));
assertTrue(testToBooleanLogicalNot(true, f64_arr, 2));
assertOptimized(testToBooleanLogicalNot);

%PrepareFunctionForOptimization(testCheckNumber);
assertEquals(2.0, testCheckNumber(true, holey_input, 0));
assertEquals(3.0, testCheckNumber(false, holey_input, 0));
%OptimizeFunctionOnNextCall(testCheckNumber);
assertEquals(2.0, testCheckNumber(true, holey_input, 0));
assertEquals(3.0, testCheckNumber(false, holey_input, 0));
assertOptimized(testCheckNumber);
assertTrue(Number.isNaN(testCheckNumber(true, holey_input, 1)));
assertUnoptimized(testCheckNumber);
