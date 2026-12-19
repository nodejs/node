// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbolev-escape-analysis
// Flags: --no-maglev-range-analysis --no-turbolev-untagged-phis

function foo(flag, arr) {
  let obj = {};
  let z = 0;
  for (let i = 0; i < 2; i++) {
    let idx = (i > 5 ? "a" : i - 1 - z) | 0;
    if (flag) arr[idx] = 0;
    z = 0.5;
    flag = true;
  }
}
%PrepareFunctionForOptimization(foo);
foo(false, [1]);
%OptimizeFunctionOnNextCall(foo);
foo(false, [1]);
assertOptimized(foo);
