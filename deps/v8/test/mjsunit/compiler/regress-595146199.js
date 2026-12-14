// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// Regression test for BranchElimination::ReduceIf accessing InputAt(0) on a
// Branch mutated in-place to Dead by CommonOperatorReducer::ReduceMerge while
// its IfFalse projection is still on GraphReducer's stack via the loop cycle.

function loop(exit, bailout, x) {
  let b = !!x;
  let a = !b;
  let v = ((a === b) === b) === b;
  let obj = {c: v, a, d: false, w: false};
  let c = obj.c;
  let w = false;
  if (bailout) return 0;
  while (true) {
    obj.w = w;
    let tk = c === true;
    obj.d = !tk;
    let t = ((obj.a === b) === b) === b;
    w = t === tk;
    c = t;
    if (obj.d) {
      obj.c;
    } else {
      obj.c;
    }
    if (exit) break;
  }
}

function trigger(bailout, x) {
  return loop(false, bailout, x);
}

%PrepareFunctionForOptimization(loop);
%PrepareFunctionForOptimization(trigger);
loop(true, false, true);
trigger(true, true);
%OptimizeFunctionOnNextCall(trigger);
assertEquals(0, trigger(true, true));
