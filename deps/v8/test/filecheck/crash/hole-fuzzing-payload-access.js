// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --hole-fuzzing --turbofan
// Flags: --no-optimize-on-next-call-optimizes-to-maglev

// CHECK: Caught harmless memory access violation (Hole trap)
const o = {a: {x: 1}};
function f(o) {
  return o.a.x;
}

%PrepareFunctionForOptimization(f);
f(o);
%OptimizeFunctionOnNextCall(f);
f(o);
o.a = %LeakHole(7);
f(o);
