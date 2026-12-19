// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --hole-fuzzing --turbofan
// Flags: --no-optimize-on-next-call-optimizes-to-maglev
// Avoid load-store-taggedness checks aborting before the zero-segment fault.
// Flags: --no-verify-turboshaft

// CHECK: Caught harmless memory access violation (first 4GB of virtual address space)

function Holder(x) {
  this.x = x;
}
const o1 = new Holder(1);
function foo(o, cond, other) {
  const v = cond ? o.x : other;
  return typeof v;
}
%PrepareFunctionForOptimization(foo);
foo(o1, true);
foo();
%OptimizeFunctionOnNextCall(foo);
Object.defineProperty(o1, 'x', {value: %LeakHole(7)});
foo(o1, true);
