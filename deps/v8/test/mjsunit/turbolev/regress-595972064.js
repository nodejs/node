// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --maglev-assert-types

const holey_double_arr = [1.5, , 2.5];
const double_arr = [1.1, 2.2];

function bar(y, other) {
  let x = 1;
  let s = 0;
  for (let i = 0; i < 2; i++) {
    s += x + 0.5;
    if (y <= 5) break;
    x = holey_double_arr[1];
  }
  let k = 0;
  let z;
  if (y <= 5) {
    k = x + 1;
    z = x;
  } else {
    z = other;
  }
  double_arr[0] = z;
  return s + k;
}

function foo(n, other) {
  let y = (n | 0) & 1;
  return bar(y, other);
}

%PrepareFunctionForOptimization(bar);
%PrepareFunctionForOptimization(foo);
holey_double_arr[1] = 2;
bar(10, 1.5);
bar(0, 1.5);
foo(0, 1.5);
foo(1, 1.5);
%OptimizeFunctionOnNextCall(foo);
double_arr[0] = 0;
assertEquals(3.5, foo(0, 1.5));
assertEquals(1, double_arr[0]);
