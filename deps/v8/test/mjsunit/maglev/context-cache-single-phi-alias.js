// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax

// Tests that KnownNodeAspects context caches normalize 1-input non-loop Phi
// aliases created by MergeDeadLoop and invalidate/filter stale pre-alias
// context-slot entries.

(function SinglePhiAliasAfterDeadLoop() {
  async function f(o) {
    let x = 1;
    let keep = () => x;
    let before = x;
    for (let i = 0; i < 2; i++) {
      o.a;
      if (typeof o === 'number') {
        await 1;
        continue;
      }
      break;
    }
    // `current_context()` here is the 1-input non-loop Phi(ctx) merged from
    // the dead-backedge loop. UnwrapAliases() keeps context caches and aliasing
    // tracking anchored on `ctx`.
    x = 2;
    return before + x + keep();
  }

  %PrepareFunctionForOptimization(f);
  assertPromiseResult(f({a: 1}), r => assertEquals(5, r));
  %OptimizeFunctionOnNextCall(f);
  assertPromiseResult(f({a: 1}), r => assertEquals(5, r));
})();

(function SinglePhiAliasDeadLoopIntoLiveLoop() {
  async function f(o) {
    let x = 1;
    let keep = () => x;
    for (let i = 0; i < 2; i++) {
      o.a;
      if (typeof o === 'number') {
        await 1;
        continue;
      }
      break;
    }
    x = 2;
    let sum = 0;
    for (let j = 0; j < 3; j++) {
      sum += x;
    }
    return sum + keep();
  }

  %PrepareFunctionForOptimization(f);
  assertPromiseResult(f({a: 1}), r => assertEquals(8, r));
  %OptimizeFunctionOnNextCall(f);
  assertPromiseResult(f({a: 1}), r => assertEquals(8, r));
})();

(function StaleAliasContextSlotClearedAfterDeadLoop() {
  async function f1(o) {
    let x = 1;
    let keep = () => x;
    for (let i = 0;; i++) {
      if (typeof o === 'number') {
        await 1;
        continue;
      }
      x = 2;
      break;
    }
    let sum = 0;
    for (let j = 0; j < 3; j++) {
      sum += x;
      if (j == 0) {
        x = 2;
      } else {
        x = 10;
      }
    }
    return sum + keep();
  }

  async function f2(o) {
    let x = 1;
    let keep = () => x;
    for (let i = 0;; i++) {
      if (typeof o === 'number') {
        await 1;
        continue;
      }
      x = 0;
      break;
    }
    let sum = 0;
    for (let j = 0; j < 3; j++) {
      sum += x;
      x = j;
    }
    return sum + keep();
  }

  %PrepareFunctionForOptimization(f1);
  assertPromiseResult(f1({}), r => assertEquals(24, r));
  assertPromiseResult(f1({}), r => assertEquals(24, r));
  %OptimizeFunctionOnNextCall(f1);
  assertPromiseResult(f1({}), r => assertEquals(24, r));

  %PrepareFunctionForOptimization(f2);
  assertPromiseResult(f2({}), r => assertEquals(3, r));
  assertPromiseResult(f2({}), r => assertEquals(3, r));
  %OptimizeFunctionOnNextCall(f2);
  assertPromiseResult(f2({}), r => assertEquals(3, r));
})();
