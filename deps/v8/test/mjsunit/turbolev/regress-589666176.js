// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev

// Test 1: Inner peeled loop merge phi used as a property receiver key in an
// enclosing loop's saved backedge KNA across a dictionary-to-fast JSArray
// length transition.
(function testInnerMergePhiHeapNumberLengthTransition() {
  const other = {length: {}};
  other.length = 0;

  function resetToFastSmi(arr) {
    arr.length = 0;
    arr.push(1, 2, 3, 4, 5, 6, 7, 8);
    arr.extra = 1;
    delete arr.extra;
  }

  function f(stop) {
    const arr = [];
    arr.length = 4294967295;
    const initialLength = arr.length;
    let found = false;
    for (let i = 0; i < 2; i++) {
      if (i === 1) {
        found = Array.prototype.includes.call(arr, arr[0]);
      }
      let first = 'first';
      while (true) {
        let target;
        if (typeof first === 'number') {
          target = arr;
        } else {
          resetToFastSmi(arr);
          target = other;
        }
        target.length = initialLength;
        if (stop) break;
        first = 1;
      }
    }
    return found;
  }

  %PrepareFunctionForOptimization(f);
  for (let i = 0; i < 3; ++i) {
    assertTrue(f(true));
  }
  %OptimizeFunctionOnNextCall(f);
  assertTrue(f(true));
  assertEquals(4294967295, other.length);
})();

// Test 2: Fast JSArray element store on iteration 2 of an outer loop after
// shrinking length in the peeled iteration of an inner loop.
(function testFastArrayElementStoreAfterInnerShrink() {
  const other = {length: 20};
  other.length = 21;

  function f(index, stop) {
    const arr = new Array(40).fill(42);
    const initialLength = arr.length;
    for (let i = 0; i < 2; i++) {
      arr[index] = 7;
      if (i === 1) return arr;
      let first = 'first';
      while (true) {
        let target;
        if (typeof first === 'number') {
          target = arr;
        } else {
          arr.length = 30;
          target = other;
        }
        target.length = initialLength;
        if (stop) break;
        first = 1;
      }
    }
    return arr;
  }

  %PrepareFunctionForOptimization(f);
  for (let i = 0; i < 5; ++i) {
    assertEquals(30, f(5, true).length);
  }
  %OptimizeFunctionOnNextCall(f);
  const result = f(35, true);
  assertEquals(36, result.length);
  assertEquals(7, result[35]);
  assertEquals(40, other.length);
})();

// Test 3: Cached property value in an outer loop's saved backedge KNA defined
// inside an inner peeled loop with zero loop-header phis.
(function testCachedPropertyBodyValueZeroHeaderPhis() {
  function makeSource(x) {
    const o = {x: 0, y: 1};
    o.x = x;
    return o;
  }
  function makeHolder(z) {
    const o = {z: 0, w: 1};
    o.z = z;
    return o;
  }
  %NeverOptimizeFunction(makeSource);
  %NeverOptimizeFunction(makeHolder);

  function f(holder, keep, updated, state, stop) {
    const initial = keep.x;
    holder.z = initial;
    for (let i = 0; i < 2; i++) {
      if (i === 1) return holder.z;
      state.step = 'first';
      while (true) {
        let src;
        if (typeof state.step === 'number') {
          src = keep;
        } else {
          src = updated;
        }
        const loaded = src.x;
        holder.z = loaded;
        if (stop) break;
        state.step = 1;
      }
    }
    return 0;
  }

  const state = {step: 'first'};
  state.step = 1;
  %PrepareFunctionForOptimization(f);
  for (let i = 0; i < 5; ++i) {
    assertEquals(
        15, f(makeHolder(100), makeSource(100), makeSource(15), state, true));
  }
  %OptimizeFunctionOnNextCall(f);
  assertEquals(
      15, f(makeHolder(100), makeSource(100), makeSource(15), state, true));
})();

// Test 4: Inner body merge phi wrapped in an Identity node removed from
// block->nodes() by MaglevInliner::RunOptimizer(), while preserving unrelated
// outer-loop invariant property loads.
(function testInlinedIdentityWrapperAndOuterInvariant() {
  function makeId() {
    return id;
  }
  function id(x) {
    makeId();
    return x;
  }
  %PrepareFunctionForOptimization(id);
  %PrepareFunctionForOptimization(makeId);
  %DisableEagerInlining(id);
  %DisableEagerInlining(makeId);

  const other = {length: 20};
  other.length = 21;

  function f(index, config, stop) {
    const arr = new Array(40).fill(42);
    const initialLength = arr.length;
    let bonus = 0;
    for (let i = 0; i < 2; i++) {
      bonus += config.delta;
      arr[index] = bonus;
      if (i === 1) return arr;
      let first = 'first';
      while (true) {
        let target;
        if (typeof first === 'number') {
          target = arr;
        } else {
          arr.length = 25;
          target = other;
        }
        const fn = makeId();
        const wrapped = fn(target);
        wrapped.length = initialLength;
        if (stop) break;
        first = 1;
      }
    }
    return arr;
  }

  const config = {delta: 3};
  %PrepareFunctionForOptimization(f);
  for (let i = 0; i < 5; ++i) {
    assertEquals(25, f(5, config, true).length);
  }
  %OptimizeFunctionOnNextCall(f);
  const result = f(30, config, true);
  assertEquals(31, result.length);
  assertEquals(6, result[30]);
  assertEquals(40, other.length);
})();

// Test 5: Context-allocated slot value defined inside an inner peeled loop and
// cached in an outer loop's saved backedge KNA.
(function testContextSlotBodyValue() {
  function makeRunner(slot) {
    slot = 1;
    return function f(a, b, count) {
      const initial = a.x;
      slot = initial;
      for (let i = 0; i < 2; i++) {
        if (i === 1) return slot;
        let first = 'first';
        let rem = count;
        while (true) {
          let src;
          if (typeof first === 'number') {
            src = a;
          } else {
            src = b;
          }
          const val = src.x;
          slot = val;
          if (--rem <= 0) break;
          first = 1;
        }
      }
      return slot;
    };
  }

  const makeBox = v => {
    const o = {x: v, z: 1};
    o.x = v;
    return o;
  };
  %NeverOptimizeFunction(makeBox);
  for (let i = 0; i < 5; ++i) {
    const fn = makeRunner(0);
    %PrepareFunctionForOptimization(fn);
    assertEquals(23, fn(makeBox(100), makeBox(23), 1));
    assertEquals(100, fn(makeBox(100), makeBox(23), 2));
  }
  const fnOpt = makeRunner(0);
  %OptimizeFunctionOnNextCall(fnOpt);
  assertEquals(23, fnOpt(makeBox(100), makeBox(23), 1));
  assertEquals(100, fnOpt(makeBox(100), makeBox(23), 2));
})();

// Test 6: Multiple peeled inner loops batched in a single pass, pruning both
// from an outer loop's saved backedge KNA while preserving each inner loop's
// own backedge KNA.
(function testMultiplePeeledInnerLoops() {
  const otherA = {length: 20};
  otherA.length = 21;
  const otherB = {length: 20};
  otherB.length = 21;

  function f(index, stop) {
    const arrA = new Array(40).fill(1);
    const arrB = new Array(40).fill(2);
    const lenA = arrA.length;
    const lenB = arrB.length;
    for (let i = 0; i < 2; i++) {
      if (i === 1) return [arrA[index], arrB[index], arrA.length, arrB.length];
      let firstA = 'first';
      while (true) {
        let target;
        if (typeof firstA === 'number') {
          target = arrA;
        } else {
          arrA.length = 10;
          target = otherA;
        }
        target.length = lenA;
        if (stop) break;
        firstA = 1;
      }
      let firstB = 'first';
      while (true) {
        let target;
        if (typeof firstB === 'number') {
          target = arrB;
        } else {
          arrB.length = 12;
          target = otherB;
        }
        target.length = lenB;
        if (stop) break;
        firstB = 1;
      }
    }
    return [];
  }

  %PrepareFunctionForOptimization(f);
  for (let i = 0; i < 5; ++i) {
    assertEquals([1, 2, 10, 12], f(5, true));
  }
  %OptimizeFunctionOnNextCall(f);
  assertEquals([undefined, undefined, 10, 12], f(25, true));
})();
