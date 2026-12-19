// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --verify-heap --turbolev
// Flags: --turbolev-escape-analysis --turbofan

const buf = new ArrayBuffer(24);
const f64 = new Float64Array(buf);
const u64 = new BigUint64Array(buf);
u64[0] = 0xfff7fffffff7ffffn;  // hole NaN
u64[1] = 0xfff6fffffff6ffffn;  // undefined NaN
u64[2] = 0x7ff4000000000000n;  // generic signalling NaN

var g_42 = 42;
function unseen() { return 1; }
const clobber = {z: 1.5};

function assertPackedNaNArray(arr) {
  assertEquals(2, arr.length);
  assertTrue(0 in arr);
  assertTrue(Number.isNaN(arr[0]));
  assertEquals(1.1, arr[1]);
}

// 1. Elided packed FixedDoubleArray whose dynamic element folds to an
//    unsilenced NaN in the post-EA PostOptimizerPhase (after the initializing
//    StoreFloat64 is removed), then rematerializes on deopt.
function initElidedPostEA(ta, idx, deopt) {
  let box = {z: 1.5};
  box.z = 0;
  clobber.z = 2.5;  // Clobbers KNA for "z" without escaping `box`.
  let v = ta[idx] - box.z;
  let arr = new Array(v, 1.1);
  %AssertEscapeAnalysisElided(box);
  %AssertEscapeAnalysisElided(arr);
  if (deopt) {
    unseen();
    return arr;
  }
  return 0;
}

for (let idx = 0; idx < 3; idx++) {
  %ClearFunctionFeedback(initElidedPostEA);
  %PrepareFunctionForOptimization(initElidedPostEA);
  initElidedPostEA(f64, 0, false);
  initElidedPostEA(f64, 1, false);
  %OptimizeFunctionOnNextCall(initElidedPostEA);
  assertPackedNaNArray(initElidedPostEA(f64, idx, true));
}

// 2. Same with a constant-folded sNaN (Math.atanh(42)), materialized as a
//    TranslatedValue::kDouble literal in MaterializeFixedDoubleArray.
function initElidedPostEAConstant(deopt) {
  let box = {z: 1.5};
  box.z = 0;
  clobber.z = 2.5;
  let v = Math.atanh(g_42) - box.z;
  let arr = new Array(v, 1.1);
  %AssertEscapeAnalysisElided(box);
  %AssertEscapeAnalysisElided(arr);
  if (deopt) {
    unseen();
    return arr;
  }
  return 0;
}

%PrepareFunctionForOptimization(initElidedPostEAConstant);
initElidedPostEAConstant(false);
initElidedPostEAConstant(false);
%OptimizeFunctionOnNextCall(initElidedPostEAConstant);
assertPackedNaNArray(initElidedPostEAConstant(true));

// 3. Elided packed FixedDoubleArray updated via StoreFixedDoubleArrayElement
//    whose stored element folds to an unsilenced NaN post-EA.
function storePackedElidedPostEA(ta, idx, deopt) {
  let box = {z: 1.5};
  box.z = 0;
  clobber.z = 2.5;
  let v = ta[idx] - box.z;
  let arr = [1.1, 2.2];
  arr[0] = v;
  %AssertEscapeAnalysisElided(box);
  %AssertEscapeAnalysisElided(arr);
  if (deopt) {
    unseen();
    return arr;
  }
  return 0;
}

for (let idx = 0; idx < 3; idx++) {
  %ClearFunctionFeedback(storePackedElidedPostEA);
  %PrepareFunctionForOptimization(storePackedElidedPostEA);
  storePackedElidedPostEA(f64, 0, false);
  storePackedElidedPostEA(f64, 1, false);
  %OptimizeFunctionOnNextCall(storePackedElidedPostEA);
  let res = storePackedElidedPostEA(f64, idx, true);
  assertEquals(2, res.length);
  assertTrue(0 in res);
  assertTrue(Number.isNaN(res[0]));
  assertEquals(2.2, res[1]);
}

// 4. Elided holey FixedDoubleArray updated via StoreFixedDoubleArrayElement
//    whose stored element folds to an unsilenced NaN post-EA; the stored NaN
//    must be silenced while the genuine hole at index 1 is preserved.
function storeHoleyElidedPostEA(ta, idx, deopt) {
  let box = {z: 1.5};
  box.z = 0;
  clobber.z = 2.5;
  let v = ta[idx] - box.z;
  let arr = [1.1, , 2.2];
  arr[0] = v;
  %AssertEscapeAnalysisElided(box);
  %AssertEscapeAnalysisElided(arr);
  if (deopt) {
    unseen();
    return arr;
  }
  return 0;
}

for (let idx = 0; idx < 3; idx++) {
  %ClearFunctionFeedback(storeHoleyElidedPostEA);
  %PrepareFunctionForOptimization(storeHoleyElidedPostEA);
  storeHoleyElidedPostEA(f64, 0, false);
  storeHoleyElidedPostEA(f64, 1, false);
  %OptimizeFunctionOnNextCall(storeHoleyElidedPostEA);
  let res = storeHoleyElidedPostEA(f64, idx, true);
  assertEquals(3, res.length);
  assertTrue(0 in res);
  assertTrue(Number.isNaN(res[0]));
  assertFalse(1 in res);
  assertEquals(2.2, res[2]);
}

// 5. Elided holey FixedDoubleArray initialized via new Array(v, undefined)
//    whose element folds to an unsilenced NaN post-EA (exercises post-EA
//    UnsafeFloat64ToHoleyFloat64 upgrade when only referenced by a snapshot
//    VirtualObject).
function initHoleyElidedPostEA(ta, idx, deopt) {
  let box = {z: 1.5};
  box.z = 0;
  clobber.z = 2.5;
  let v = ta[idx] - box.z;
  let arr = new Array(v, undefined);
  %AssertEscapeAnalysisElided(box);
  %AssertEscapeAnalysisElided(arr);
  if (deopt) {
    unseen();
    return arr;
  }
  return 0;
}

for (let idx = 0; idx < 3; idx++) {
  %ClearFunctionFeedback(initHoleyElidedPostEA);
  %PrepareFunctionForOptimization(initHoleyElidedPostEA);
  initHoleyElidedPostEA(f64, 0, false);
  initHoleyElidedPostEA(f64, 1, false);
  %OptimizeFunctionOnNextCall(initHoleyElidedPostEA);
  let res = initHoleyElidedPostEA(f64, idx, true);
  assertEquals(2, res.length);
  assertTrue(0 in res);
  assertTrue(Number.isNaN(res[0]));
  assertTrue(1 in res);
  assertEquals(undefined, res[1]);
}
