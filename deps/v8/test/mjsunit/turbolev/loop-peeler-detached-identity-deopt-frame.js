// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbofan
// Flags: --max-turbolev-eager-inlined-bytecode-size=0 --maglev-verify-dominance

// Detached Identity (removed from its block by MaglevGraphOptimizer during
// MaglevInliner::Run when a callee returns a constant function) referenced by a
// deopt frame inside a loop body that is subsequently peeled. NodeCloner::Lookup
// must resolve the detached Identity to the cloned body value rather than
// leaving the peeled frame pointing into the original loop.
function helper(x) {
  return x;
}
function getFn() {
  return helper;
}
function id(o) {
  return o;
}

function f(arr, k) {
  let sum = 0;
  for (let i = 0; i < arr.length; i++) {
    let v = id(arr[i]);
    let g = getFn();
    sum += k.y;
    sum += g(v);
  }
  return sum;
}

%PrepareFunctionForOptimization(helper);
%PrepareFunctionForOptimization(getFn);
%PrepareFunctionForOptimization(id);
%PrepareFunctionForOptimization(f);
const k = {y: 1};
assertEquals(9, f([1, 2, 3], k));
assertEquals(12, f([2, 3, 4], k));
%OptimizeFunctionOnNextCall(f);
assertEquals(15, f([3, 4, 5], k));
// Deopt in the first (peeled) iteration: the frame must hold arr[0].
assertEquals(18, f([3, 4, 5], {z: 0, y: 2}));
