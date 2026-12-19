// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbolev-escape-analysis

// Verify that Turbolev escape analysis properly unlinks the non-taken successor
// and initializes Jump::predecessor_id when folding BranchIfReferenceEqual on
// elided allocations, so the subsequent PostOptimizerPhase KNA pass does not
// walk an unreachable block with null KnownNodeAspects.

function assertThrowsValue(fn, expected) {
  let caught = false;
  try {
    fn();
  } catch (e) {
    caught = true;
    assertEquals(expected, e);
  }
  assertTrue(caught);
}

(function testOneElidedAllocation() {
  function inner(x, n, warm) {
    let y = warm ? 0 : x.v;
    let o = {v: 1};
    let p = o;
    let q = x;
    for (let i = 0;; i++) {
      let r = (q == p);
      if (!warm && (n & 1) < 2) {
        throw (r ? 10 : 20) + o.v + y;
      }
      if (i >= 1) break;
      p = null;
      q = null;
    }
    return 0;
  }
  function run(x, n) {
    return inner(x, n, false);
  }
  const g = {v: 2};
  %PrepareFunctionForOptimization(inner);
  %PrepareFunctionForOptimization(run);
  for (let k = 0; k < 10; k++) inner(null, 0, true);
  assertThrowsValue(() => inner(g, 0, false), 23);
  assertThrowsValue(() => run(g, 0), 23);
  assertThrowsValue(() => run(g, 1), 23);
  %OptimizeFunctionOnNextCall(run);
  assertThrowsValue(() => run(g, 0), 23);
})();

(function testTwoDifferentElidedAllocations() {
  function inner(n, warm) {
    let o1 = {v: 1};
    let o2 = {v: 2};
    let p = o1;
    let q = o2;
    for (let i = 0;; i++) {
      let r = (q == p);
      if (!warm && (n & 1) < 2) {
        throw (r ? 10 : 20) + o1.v + o2.v;
      }
      if (i >= 1) break;
      p = null;
      q = null;
    }
    return 0;
  }
  function run(n) {
    return inner(n, false);
  }
  %PrepareFunctionForOptimization(inner);
  %PrepareFunctionForOptimization(run);
  for (let k = 0; k < 10; k++) inner(0, true);
  assertThrowsValue(() => inner(0, false), 23);
  assertThrowsValue(() => run(0), 23);
  assertThrowsValue(() => run(1), 23);
  %OptimizeFunctionOnNextCall(run);
  assertThrowsValue(() => run(0), 23);
})();
