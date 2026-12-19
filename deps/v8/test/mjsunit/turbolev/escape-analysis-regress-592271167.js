// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbolev-escape-analysis
// Flags: --no-maglev-range-analysis --no-turbolev-untagged-phis

function foo(flag, arr) {
  // An allocation, so that escape analysis has something to analyze.
  let obj = {};
  let x = -2147483648;
  for (let i = 0; i < 2; i++) {
    // In the peeled first iteration, -x is the constant 2^31, and
    // `-x | 0` is -2^31. The store is dead, since the bounds check before it
    // always fails.
    if (flag) arr[-x | 0] = 0;
    x = 0;
    flag = true;
  }
}
%PrepareFunctionForOptimization(foo);

let arr = [1];
assertEquals(undefined, foo(false, arr));
assertEquals([0], arr);

%OptimizeFunctionOnNextCall(foo);
arr = [1];
assertEquals(undefined, foo(false, arr));
assertEquals([0], arr);
assertOptimized(foo);
