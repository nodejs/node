// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --heap-snapshot-on-gc=1
// Flags: --heap-snapshot-path=/dev/null

function target(a, b) {
  return a + b;
}

function foo(x) {
  let bound = target.bind(null, 1, 2);
  let wrapper = { a: bound };
  let y = x + 1;
  if (x === "deopt") return [wrapper, bound, y];
  return y;
}

%PrepareFunctionForOptimization(foo);
foo(1);
foo(2);
%OptimizeFunctionOnNextCall(foo);
assertEquals(2, foo(1));

// Trigger a GC during deoptimizer Pass-1 materialization after allocating the
// partially-initialized JSBoundFunction (when allocating its bound_arguments
// FixedArray).
%SetAllocationTimeout(1000, 2, false);
const result = foo("deopt");
%SetAllocationTimeout(-1, -1, false);

assertEquals(result[0].a, result[1]);
assertEquals(3, result[1]());
