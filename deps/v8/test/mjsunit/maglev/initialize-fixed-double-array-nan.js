// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --verify-heap --maglev
// Flags: --maglev-non-eager-inlining

const buf = new ArrayBuffer(24);
const f64 = new Float64Array(buf);
const u64 = new BigUint64Array(buf);
u64[0] = 0xfff7fffffff7ffffn;  // hole NaN
u64[1] = 0xfff6fffffff6ffffn;  // undefined NaN
u64[2] = 0x7ff4000000000000n;  // generic signalling NaN

const outBuf = new ArrayBuffer(8);
const outF64 = new Float64Array(outBuf);
const outU64 = new BigUint64Array(outBuf);

var g_42 = 42;
function unseen() { return 1; }

function dummy(flag) {
  if (flag) {
    let q = 1;
    for (let i = 0; i < 10; ++i) q += i;
  }
  return -0;
}

// 1. Elided packed FixedDoubleArray rematerialized on deopt.
function initPackedElided(ta, idx, flag, deopt) {
  let v = ta[idx] + dummy(flag);
  let arr = new Array(v, 1.1);
  if (deopt) {
    unseen();
    return arr;
  }
  return 0;
}

for (let idx = 0; idx < 3; idx++) {
  %ClearFunctionFeedback(initPackedElided);
  %PrepareFunctionForOptimization(dummy);
  %PrepareFunctionForOptimization(initPackedElided);
  initPackedElided(f64, 0, false, false);
  initPackedElided(f64, 1, false, false);
  %OptimizeMaglevOnNextCall(initPackedElided);
  let res = initPackedElided(f64, idx, false, true);
  assertEquals(2, res.length);
  assertTrue(0 in res);
  assertTrue(Number.isNaN(res[0]));
  assertEquals(1.1, res[1]);
}

// 2. Elided holey FixedDoubleArray rematerialized on deopt.
function initHoleyElided(ta, idx, flag, deopt) {
  let v = ta[idx] + dummy(flag);
  let arr = new Array(v, undefined);
  if (deopt) {
    unseen();
    return arr;
  }
  return 0;
}

for (let idx = 0; idx < 3; idx++) {
  %ClearFunctionFeedback(initHoleyElided);
  %PrepareFunctionForOptimization(dummy);
  %PrepareFunctionForOptimization(initHoleyElided);
  initHoleyElided(f64, 0, false, false);
  initHoleyElided(f64, 1, false, false);
  %OptimizeMaglevOnNextCall(initHoleyElided);
  let res = initHoleyElided(f64, idx, false, true);
  assertEquals(2, res.length);
  assertTrue(0 in res);
  assertTrue(Number.isNaN(res[0]));
  assertTrue(1 in res);
  assertEquals(undefined, res[1]);
}

// 3. Inline silencing in StoreFloat64 and StoreFixedDoubleArrayElement must
//    not clobber a live input register still used after the store.
function storeAndReuse(ta, idx, dst, out) {
  let v = ta[idx];
  let arr = new Array(v, 1.1);
  dst[0] = v;
  out[0] = v;
  return arr;
}

%PrepareFunctionForOptimization(storeAndReuse);
storeAndReuse(f64, 0, [1.5, 2.5], outF64);
storeAndReuse(f64, 1, [1.5, 2.5], outF64);
%OptimizeMaglevOnNextCall(storeAndReuse);
for (let idx = 0; idx < 3; idx++) {
  let dst = [1.5, 2.5];
  let arr = storeAndReuse(f64, idx, dst, outF64);
  assertTrue(0 in arr);
  assertTrue(Number.isNaN(arr[0]));
  assertTrue(0 in dst);
  assertTrue(Number.isNaN(dst[0]));
  // Verifies UseAndClobberRegister preserved the live register (relies on
  // sink-side silencing not quieting `v` eagerly).
  assertEquals(u64[idx], outU64[0]);
}

// 4. Constant-folded sNaN (Math.atanh(42)) stored via StoreFloat64 and
//    StoreFixedDoubleArrayElement.
function storeConstSNaN(dst) {
  let v = Math.atanh(g_42);
  let arr = new Array(v, 1.1);
  dst[0] = v;
  return arr;
}

%PrepareFunctionForOptimization(storeConstSNaN);
storeConstSNaN([1.5, 2.5]);
storeConstSNaN([1.5, 2.5]);
%OptimizeMaglevOnNextCall(storeConstSNaN);
let dst = [1.5, 2.5];
let arr = storeConstSNaN(dst);
assertTrue(0 in arr);
assertTrue(Number.isNaN(arr[0]));
assertTrue(0 in dst);
assertTrue(Number.isNaN(dst[0]));

// 5. Elided packed FixedDoubleArray with a constant-folded sNaN (exercises
//    StoreDoubleLiteral canonicalization in MaterializeFixedDoubleArray).
function initConstSNaNElided(deopt) {
  let v = Math.atanh(g_42);
  let arr = new Array(v, 1.1);
  if (deopt) {
    unseen();
    return arr;
  }
  return 0;
}

%PrepareFunctionForOptimization(initConstSNaNElided);
initConstSNaNElided(false);
initConstSNaNElided(false);
%OptimizeMaglevOnNextCall(initConstSNaNElided);
let res = initConstSNaNElided(true);
assertEquals(2, res.length);
assertTrue(0 in res);
assertTrue(Number.isNaN(res[0]));
assertEquals(1.1, res[1]);
