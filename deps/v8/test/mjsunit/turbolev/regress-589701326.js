// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev

const kHeap42 = %AllocateHeapNumberWithValue(42);

// Single-exit peeled loop where an in-loop HeapObject field store emits
// CheckHeapObject on the header phi and a post-loop store omits its check.
(function testSingleExitPeelMerge() {
  const o = {h: 's'};
  o.h = {};

  function store(n, index) {
    const big = index | 0x40000000;
    o.h = big;
    let x = big;
    for (let i = 0; i < n; i++) {
      x = i === 0 ? big : kHeap42;
    }
    for (let j = 0;; j++) {
      o.h = x;
      if (j >= (index & 1)) break;
      x |= j;
    }
    o.h = x;
    return x | 0;
  }

  function isTruthy() {
    return o.h ? true : false;
  }

  %PrepareFunctionForOptimization(store);
  %PrepareFunctionForOptimization(isTruthy);
  store(1, 0);
  store(1, 1);
  assertTrue(isTruthy());

  %OptimizeFunctionOnNextCall(store);
  %OptimizeFunctionOnNextCall(isTruthy);
  store(1, 1);
  assertTrue(isTruthy());

  assertEquals(42, store(3, 0));
  %HeapObjectVerify(o);
  assertTrue(isTruthy());
  assertEquals(42, Object.getOwnPropertyDescriptors(o).h.value);

  // Taking the backedge on a Smi-ranged value must deopt at the in-loop check.
  assertEquals(42, store(3, 1));
  %HeapObjectVerify(o);
  assertTrue(isTruthy());
})();

// Multi-exit peeled loop with both conditional (edge-split) and unconditional
// exits merging into the peel-exit-merge phi.
(function testMultiExitPeelMerge() {
  const o = {h2: 's'};
  o.h2 = {};

  function storeMultiExit(n, limit, index, early) {
    const big = index | 0x40000000;
    o.h2 = big;
    let x = big;
    for (let i = 0; i < n; i++) {
      x = i === 0 ? big : kHeap42;
    }
    for (let j = 0;; j++) {
      if (early && j >= limit) {
        o.h2 = x;
        break;
      }
      o.h2 = x;
      if (j >= limit + 1) break;
      x |= 2;
    }
    o.h2 = x;
    return x | 0;
  }

  %PrepareFunctionForOptimization(storeMultiExit);
  storeMultiExit(1, 0, 0, true);
  storeMultiExit(1, 1, 1, false);

  %OptimizeFunctionOnNextCall(storeMultiExit);
  storeMultiExit(1, 1, 1, false);

  assertEquals(42, storeMultiExit(3, 0, 0, true));
  %HeapObjectVerify(o);
  assertEquals(42, storeMultiExit(3, -1, 0, false));
  %HeapObjectVerify(o);
  assertEquals(42, Object.getOwnPropertyDescriptors(o).h2.value);

  assertEquals(42, storeMultiExit(3, 0, 0, false));
  %HeapObjectVerify(o);
})();

// Peeled loop where one in-loop branch proves !Smi via CheckInstanceType
// (BIGINT_TYPE) and the other via CheckHeapObject, eliding the post-loop check.
(function testCheckInstanceTypeBigIntPeelMerge() {
  const o = {h3: 's'};
  o.h3 = {};

  function store(n, limit, index, isBigInt, alt) {
    const big = index | 0x40000000;
    o.h3 = big;
    let x = big;
    for (let i = 0; i < n; i++) {
      x = i === 0 ? big : kHeap42;
    }
    for (let j = 0;; j++) {
      if (isBigInt && j === 2) {
        -x;
      } else {
        o.h3 = x;
      }
      if (j >= limit) break;
      x = (j === 1 && isBigInt) ? alt : (x | j);
    }
    o.h3 = x;
    return isBigInt ? 0 : (x | 0);
  }

  function isTruthy() {
    return o.h3 ? true : false;
  }

  %PrepareFunctionForOptimization(store);
  %PrepareFunctionForOptimization(isTruthy);
  store(1, 2, 1, true, 1n);
  store(1, 0, 0, false, 0);
  store(1, 1, 1, false, 0);
  assertTrue(isTruthy());

  %OptimizeFunctionOnNextCall(store);
  %OptimizeFunctionOnNextCall(isTruthy);
  store(1, 1, 1, false, 0);
  assertTrue(isTruthy());

  assertEquals(42, store(3, 0, 0, false, 0));
  %HeapObjectVerify(o);
  assertTrue(isTruthy());
})();
