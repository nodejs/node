// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --hole-fuzzing --turbofan
// Flags: --no-optimize-on-next-call-optimizes-to-maglev
// Avoid load-store-taggedness checks aborting before the zero-segment fault.
// Flags: --no-verify-turboshaft

// CHECK: Caught harmless memory access violation (first 4GB of virtual address space)

const obj = {a: 1};
obj.a = %LeakHole(7);

function readProp(o) {
  return o.a;
}

%PrepareFunctionForOptimization(readProp);
readProp(obj);
%OptimizeFunctionOnNextCall(readProp);

print(readProp(obj));
