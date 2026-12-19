// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax --maglev-non-eager-inlining
// Flags: --max-maglev-eager-inlined-bytecode-size=0

// Tests that duplicate PREVIOUS_INDEX context loads share the same canonical
// (root, depth, offset) context-slot cache key even when
// loaded_context_constants_ drops or has a stale parent-context entry.

// Warm-up loops run 15 iterations per closure so `setX` allocates a feedback
// vector lazily and is eligible for non-eager inlining (preparing it inside `f`
// would introduce a side effect).
function sideEffect() {}
%NeverOptimizeFunction(sideEffect);

(function AliasEquivalentPrevContextCollision() {
  function outer0(init) {
    let x = init;
    let y = 10;

    function outer1(z) {
      let local1 = z;

      async function f(o, v) {
        // Non-eagerly inlined closure sharing f's incoming context.
        function setX(val) {
          x = val;
        }

        // Dead resumable loop: caches {loop_ctx1, PREVIOUS_INDEX} => prev1.
        let tmp = 0;
        for (let i = 0;; i++) {
          if (typeof o === 'number') {
            await 1;
            continue;
          }
          tmp = y;
          break;
        }

        // Clears loaded_context_slots_ and resets may_have_aliasing_contexts_
        // while retaining loaded_context_constants_.
        sideEffect();

        // After MergeDeadLoop, loop_ctx1 aliases ctx0, so this caches
        // {ctx0, PREVIOUS_INDEX} => prev2 alongside {loop_ctx1, PREVIOUS_INDEX}.
        let t2 = x;

        // Live non-resumable loop: snapshots both entries into backedge KNA.
        let sum = 0;
        for (let j = 0; j < 3; j++) {
          sum += x;
        }

        // Non-eagerly inlined store must invalidate the cached load of x.
        setX(v);

        return [t2, x, sum, tmp, local1];
      }
      return f;
    }
    return outer1;
  }

  // Multiple closures avoid FunctionContextSpecialization.
  const f1 = outer0(1)(100);
  const f2 = outer0(2)(200);

  %PrepareFunctionForOptimization(f1);
  %PrepareFunctionForOptimization(f2);
  for (let i = 0; i < 15; i++) {
    f1({}, 5);
    f2({}, 6);
  }
  %OptimizeMaglevOnNextCall(f1);
  assertPromiseResult(f1({}, 42), r => assertEquals([5, 42, 15, 10, 100], r));
})();

(function NonAliasPrevContextCollisionAcrossLoops() {
  function outer0(init) {
    let x = init;
    let y = 10;

    function outer1(z) {
      let local1 = z;

      async function f(o, v) {
        function setX(val) {
          x = val;
        }

        // Dead resumable loop: caches {loop_ctx1, PREVIOUS_INDEX} => prev1.
        let tmp = 0;
        for (let i = 0;; i++) {
          if (typeof o === 'number') {
            await 1;
            continue;
          }
          tmp = y;
          break;
        }

        sideEffect();

        // Inner loop prevents peeling so the loop's parent-context load stays
        // in the body and is not yet Identity(prev1) at the loop header merge.
        let sum1 = 0;
        for (let j = 0; j < 2; j++) {
          for (let m = 0; m < 1; m++) {}
          sum1 += x;
        }

        // If MergeForLoop dropped {ctx0, PREVIOUS_INDEX}, prev2 stays distinct
        // from prev1 and collides again at the next loop header.
        let t2 = x;

        let sum2 = 0;
        for (let k = 0; k < 2; k++) {
          sum2 += x;
        }

        setX(v);
        return [t2, x, sum1, sum2, tmp, local1];
      }
      return f;
    }
    return outer1;
  }

  const f1 = outer0(1)(100);
  const f2 = outer0(2)(200);

  %PrepareFunctionForOptimization(f1);
  %PrepareFunctionForOptimization(f2);
  for (let i = 0; i < 15; i++) {
    f1({}, 5);
    f2({}, 6);
  }
  %OptimizeMaglevOnNextCall(f1);
  assertPromiseResult(
      f1({}, 42), r => assertEquals([5, 42, 10, 10, 10, 100], r));
})();

(function MidPassDemotedResumableLoopContext() {
  const c = {a: 1};
  function getC() {
    return c;
  }
  %PrepareFunctionForOptimization(getC);

  function outer0(init) {
    let x = init;
    let y = 10;

    function outer1(z) {
      let local1 = z;

      async function f(flag, doAwait, v) {
        function setX(val) {
          x = val;
        }

        // Resumable loop kept live during graph building (caches
        // {loop_ctx, PREVIOUS_INDEX} => prev1), then demoted mid-pass by
        // TurnLoopIntoRegularBlock when CheckMaps on inlined getC() fails.
        let tmp = 0;
        for (let i = 0;; i++) {
          tmp = y;
          if (flag) {
            flag = false;
            if (doAwait) await 1;
            getC().a;
            continue;
          }
          break;
        }

        sideEffect();
        let t2 = x;
        setX(v);
        return [t2, x, tmp, local1];
      }
      return f;
    }
    return outer1;
  }

  const f1 = outer0(1)(100);
  const f2 = outer0(2)(200);

  %PrepareFunctionForOptimization(f1);
  %PrepareFunctionForOptimization(f2);
  for (let i = 0; i < 15; i++) {
    f1(i < 5, false, 5);
    f2(i < 5, false, 6);
  }
  // Transition c's map so non-eagerly inlined getC().a deopts during
  // MaglevGraphOptimizer.
  c.b = 2;

  %OptimizeMaglevOnNextCall(f1);
  assertPromiseResult(
      f1(false, false, 42), r => assertEquals([5, 42, 10, 100], r));
})();
