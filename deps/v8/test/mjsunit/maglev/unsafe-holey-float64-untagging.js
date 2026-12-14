// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev

const arr = [1.5, , 2.5];

function foo(cond) {
  // HoleyFloat64 Phi stored via UnsafeNumberOrOddballToHoleyFloat64; phi
  // untagging should bypass the untagging instead of boxing and unboxing.
  let p = cond ? undefined : 2.5;
  arr[0] = p;
  return 1;
}

%PrepareFunctionForOptimization(foo);
foo(true);
foo(false);

%OptimizeMaglevOnNextCall(foo);
assertEquals(1, foo(false));
assertEquals(2.5, arr[0]);
assertEquals(1, foo(true));
assertEquals(undefined, arr[0]);
