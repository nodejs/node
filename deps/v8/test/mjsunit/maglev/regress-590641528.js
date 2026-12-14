// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev-non-eager-inlining

let g_undef = undefined;
let g_true = true;
let g_obj = { b: 1 };
let holey_double_arr = [1.1, , 2.2];

function getInt32(a, b) {
  let c1 = 1, c2 = 2, c3 = 3, c4 = 4, c5 = 5, c6 = 6, c7 = 7, c8 = 8;
  let d1 = 1, d2 = 2, d3 = 3, d4 = 4, d5 = 5, d6 = 6, d7 = 7, d8 = 8;
  return (a + b) | 0;
}

function abortFn(mode) {
  let a = 1, b = 2, c = 3, d = 4, e = 5, f = 6, g = 7, h = 8, i = 9;
  g_obj = mode ? g_obj : 1;
}

function storeBoth(mode, x, y) {
  if (mode) return;
  holey_double_arr[0] = x;
  holey_double_arr[1] = y;
}

let run_foo = true;
function foo(mode, cond, a, b) {
  if (!run_foo) return;
  let r = getInt32(a, b);
  if (mode) r = cond ? g_undef : g_true;
  let p = r;
  if (cond) {
    g_undef = r;
  } else {
    g_true = r;
    p = g_true;
    abortFn(mode);
  }
  storeBoth(mode, r, p);
}

function main(cond, a, b) {
  return foo(0, cond, a, b);
}

%PrepareFunctionForOptimization(getInt32);
%PrepareFunctionForOptimization(abortFn);
%PrepareFunctionForOptimization(storeBoth);
%PrepareFunctionForOptimization(foo);
%PrepareFunctionForOptimization(main);

storeBoth(0, 1.1, 2.2);
storeBoth(0, 1.1, 2.2);

foo(1, 1, 1, 2);
for (let i = 0; i < 60; i++) {
  foo(1, 0, i, i + 1);
}
run_foo = false;
main(0, 1, 2);
main(1, 1, 2);

%OptimizeFunctionOnNextCall(main);
main(0, 1, 2);

function addOddball(cond) {
  let v = cond ? undefined : true;
  return v + 1.5;
}
%PrepareFunctionForOptimization(addOddball);
assertTrue(Number.isNaN(addOddball(true)));
assertEquals(2.5, addOddball(false));
%OptimizeFunctionOnNextCall(addOddball);
assertTrue(Number.isNaN(addOddball(true)));
assertEquals(2.5, addOddball(false));

function cmpBoolean(cond) {
  let v = cond ? undefined : true;
  return v < 1.5;
}
%PrepareFunctionForOptimization(cmpBoolean);
assertTrue(cmpBoolean(false));
%OptimizeFunctionOnNextCall(cmpBoolean);
assertTrue(cmpBoolean(false));
assertFalse(cmpBoolean(true));

function storeHoley(cond) {
  let v = cond ? undefined : true;
  holey_double_arr[0] = v;
  holey_double_arr[1] = v;
}
%PrepareFunctionForOptimization(storeHoley);
storeHoley(true);
%OptimizeFunctionOnNextCall(storeHoley);
storeHoley(true);
assertEquals(undefined, holey_double_arr[0]);
assertEquals(undefined, holey_double_arr[1]);
