// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --verify-heap --turbolev

const buf = new ArrayBuffer(24);
const f64 = new Float64Array(buf);
const u64 = new BigUint64Array(buf);
u64[0] = 0xfff7fffffff7ffffn;  // hole NaN
u64[1] = 0xfff6fffffff6ffffn;  // undefined NaN
u64[2] = 0x7ff4000000000000n;  // generic signalling NaN

var g_42 = 42;
function unseen() { return 1; }

function assertPackedNaNArray(arr) {
  assertEquals(2, arr.length);
  assertTrue(0 in arr);
  assertTrue(Number.isNaN(arr[0]));
  assertEquals(1.1, arr[1]);
}

function assertHoleyNaNAndUndefinedArray(arr) {
  assertEquals(2, arr.length);
  assertTrue(0 in arr);
  assertTrue(Number.isNaN(arr[0]));
  assertTrue(1 in arr);
  assertEquals(undefined, arr[1]);
}

// 1. Escaped packed FixedDoubleArray initialized from an identity-folded
//    Float64Subtract in MaglevGraphOptimizer (silenced at lowering by
//    StoreFloat64 with kInitializingSilenced).
function initSub(arg, ta, idx) {
  let i = arg & 3;
  let zero = i < 10 ? 0 : 1.5;
  let v = ta[idx] - zero;
  return new Array(v, 1.1);
}

%PrepareFunctionForOptimization(initSub);
initSub(1, f64, 0);
initSub(2, f64, 1);
%OptimizeFunctionOnNextCall(initSub);
assertPackedNaNArray(initSub(1, f64, 0));
assertPackedNaNArray(initSub(1, f64, 1));
assertPackedNaNArray(initSub(1, f64, 2));

// 2. Same with a constant-folded sNaN (Math.atanh(42)) through a HoleyFloat64
//    phi.
function initAtanhPhi(arg) {
  let i = arg & 3;
  let phi = i < 10 ? Math.atanh(g_42) : undefined;
  let zero = i < 10 ? 0 : 1.5;
  let v = phi - zero;
  return new Array(v, 1.1);
}

%PrepareFunctionForOptimization(initAtanhPhi);
initAtanhPhi(1);
initAtanhPhi(2);
%OptimizeFunctionOnNextCall(initAtanhPhi);
assertPackedNaNArray(initAtanhPhi(1));

// 3. Elided packed FixedDoubleArray folded before escape analysis and
//    rematerialized on deopt (silenced by MaterializeFixedDoubleArray for
//    TranslatedValue::kDouble).
function initElidedPreEA(arg, ta, idx, deopt) {
  let i = arg & 3;
  let zero = i < 10 ? 0 : 1.5;
  let v = ta[idx] - zero;
  let arr = new Array(v, 1.1);
  if (deopt) {
    unseen();
    return arr;
  }
  return 0;
}

for (let idx = 0; idx < 3; idx++) {
  %ClearFunctionFeedback(initElidedPreEA);
  %PrepareFunctionForOptimization(initElidedPreEA);
  initElidedPreEA(1, f64, 0, false);
  initElidedPreEA(2, f64, 1, false);
  %OptimizeFunctionOnNextCall(initElidedPreEA);
  assertPackedNaNArray(initElidedPreEA(1, f64, idx, true));
}

// 4. Elided holey FixedDoubleArray folded before escape analysis and
//    rematerialized on deopt (kDouble element silenced, kHoleyDouble
//    undefined preserved).
function initHoleyElidedPreEA(arg, ta, idx, deopt) {
  let i = arg & 3;
  let zero = i < 10 ? 0 : 1.5;
  let v = ta[idx] - zero;
  let arr = new Array(v, undefined);
  if (deopt) {
    unseen();
    return arr;
  }
  return 0;
}

for (let idx = 0; idx < 3; idx++) {
  %ClearFunctionFeedback(initHoleyElidedPreEA);
  %PrepareFunctionForOptimization(initHoleyElidedPreEA);
  initHoleyElidedPreEA(1, f64, 0, false);
  initHoleyElidedPreEA(2, f64, 1, false);
  %OptimizeFunctionOnNextCall(initHoleyElidedPreEA);
  assertHoleyNaNAndUndefinedArray(initHoleyElidedPreEA(1, f64, idx, true));
}

// 5. Math.min / Math.max identity fold into packed FixedDoubleArray.
function initMinMax(ta, idx, is_min) {
  let x = ta[idx];
  let v = is_min ? Math.min(x, x) : Math.max(x, x);
  return new Array(v, 1.1);
}

%PrepareFunctionForOptimization(initMinMax);
initMinMax(f64, 0, true);
initMinMax(f64, 1, false);
%OptimizeFunctionOnNextCall(initMinMax);
assertPackedNaNArray(initMinMax(f64, 0, true));
assertPackedNaNArray(initMinMax(f64, 1, false));
assertPackedNaNArray(initMinMax(f64, 2, true));
