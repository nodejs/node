// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbofan

const kSpecialValues = [
  0.0,
  -0.0,
  1.5,
  -1.5,
  NaN,
  Infinity,
  -Infinity,
  Number.MAX_VALUE,
  -Number.MAX_VALUE,
  Number.MIN_VALUE,
  -Number.MIN_VALUE,
  Number.EPSILON,
  0x80000000,
  0xffffffff,
  -2147483649.25,
];

function valueForIndex(i) {
  if (i < kSpecialValues.length) return kSpecialValues[i];
  return (i % 2 === 0 ? 1 : -1) * (i + 0.125);
}

function assertSameDouble(expected, actual, msg) {
  if (Number.isNaN(expected)) {
    assertTrue(Number.isNaN(actual), msg);
  } else {
    assertTrue(Object.is(expected, actual), msg);
  }
}

// Grow PACKED_DOUBLE_ELEMENTS via optimized keyed store (calls
// Builtin::kGrowFastDoubleElements).
(function testPackedDoubleKeyedStoreGrowth() {
  function store(arr, idx, val) {
    arr[idx] = val;
  }

  %PrepareFunctionForOptimization(store);
  let warmup = [1.5];
  for (let i = 0; i < 40; i++) {
    store(warmup, i, i + 0.5);
  }
  %OptimizeFunctionOnNextCall(store);
  store(warmup, 40, 40.5);
  assertOptimized(store);

  // Cover small and larger odd/even lengths across the 2x-unrolled loop and
  // odd-element tail.
  const initialLengths = [
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 15, 16, 17, 18, 31, 32, 33, 63, 64, 65,
    127, 128, 129, 513,
  ];
  for (const initLen of initialLengths) {
    // Construct a fresh PACKED_DOUBLE_ELEMENTS array of exact length initLen.
    let arr = [];
    if (initLen > 0) {
      arr.push(1.5);
      arr.length = 0;
      for (let i = 0; i < initLen; i++) {
        arr.push(valueForIndex(i));
      }
      assertTrue(%HasDoubleElements(arr));
      assertFalse(%HasHoleyElements(arr));
    } else {
      // Transition empty array to PACKED_DOUBLE_ELEMENTS via push+pop.
      arr.push(1.5);
      arr.pop();
      assertTrue(%HasDoubleElements(arr));
    }

    // Grow across several backing-store reallocations.
    const targetLen = initLen + 100;
    for (let i = initLen; i < targetLen; i++) {
      store(arr, i, valueForIndex(i));
    }
    assertTrue(%HasDoubleElements(arr));
    assertFalse(%HasHoleyElements(arr));
    assertEquals(targetLen, arr.length);

    for (let i = 0; i < targetLen; i++) {
      assertSameDouble(
          valueForIndex(i), arr[i], `packed initLen=${initLen} idx=${i}`);
    }
  }
})();

// Grow HOLEY_DOUBLE_ELEMENTS via optimized keyed store, preserving holes as
// true holes alongside special IEEE-754 bit patterns (-0.0, NaN, subnormals).
(function testHoleyDoubleKeyedStoreGrowth() {
  function storeHoley(arr, idx, val) {
    arr[idx] = val;
  }

  %PrepareFunctionForOptimization(storeHoley);
  let warmup = [1.5, , 2.5];
  for (let i = 3; i < 40; i += 2) {
    storeHoley(warmup, i, i + 0.5);
  }
  %OptimizeFunctionOnNextCall(storeHoley);
  storeHoley(warmup, 41, 41.5);
  assertOptimized(storeHoley);

  // Test multiple hole patterns: leading hole, trailing hole, alternating
  // even/odd holes, and sparse gaps.
  const patterns = [
    i => i % 2 === 0,       // holes at even indices (including index 0)
    i => i % 2 === 1,       // holes at odd indices
    i => i % 3 === 0,       // every 3rd index is a hole
    i => i < 5 || i > 60,   // leading & trailing hole runs
    i => true,              // all holes before growth store
  ];

  for (let p = 0; p < patterns.length; p++) {
    const isHole = patterns[p];
    for (const initLen of [1, 2, 3, 4, 5, 17, 32, 33, 65]) {
      // Deleting the only element from a large all-hole array transitions to
      // dictionary elements; keep all-hole pattern within fast-elements size.
      if (p === 4 && initLen > 33) continue;
      let arr = new Array(initLen);
      // Force HOLEY_DOUBLE_ELEMENTS.
      arr[0] = 1.5;
      delete arr[0];
      for (let i = 0; i < initLen; i++) {
        if (!isHole(i)) {
          arr[i] = valueForIndex(i);
        }
      }
      assertTrue(%HasDoubleElements(arr));
      assertTrue(%HasHoleyElements(arr));

      // Trigger growth past initial capacity, introducing a gap as well.
      const finalIdx = initLen + 73;
      storeHoley(arr, initLen + 1, valueForIndex(initLen + 1));
      storeHoley(arr, initLen + 25, valueForIndex(initLen + 25));
      storeHoley(arr, finalIdx, valueForIndex(finalIdx));

      assertTrue(%HasDoubleElements(arr));
      assertTrue(%HasHoleyElements(arr));
      assertEquals(finalIdx + 1, arr.length);

      for (let i = 0; i < initLen; i++) {
        if (isHole(i)) {
          assertFalse(i in arr, `hole lost p=${p} initLen=${initLen} idx=${i}`);
          assertEquals(undefined, arr[i]);
        } else {
          assertTrue(i in arr, `elem lost p=${p} initLen=${initLen} idx=${i}`);
          assertSameDouble(
              valueForIndex(i), arr[i], `holey p=${p} initLen=${initLen} i=${i}`);
        }
      }
      assertFalse(initLen in arr);
      assertSameDouble(valueForIndex(initLen + 1), arr[initLen + 1]);
      assertFalse((initLen + 2) in arr);
      assertSameDouble(valueForIndex(initLen + 25), arr[initLen + 25]);
      assertSameDouble(valueForIndex(finalIdx), arr[finalIdx]);
    }
  }
})();

// Grow PACKED_DOUBLE_ELEMENTS via Array.prototype.push and verify large growth
// (crossing new-space max length and triggering GC during LAB exhaustion).
(function testPushAndLargeDoubleGrowth() {
  function buildArray(n) {
    let a = [0.5];
    a.pop();
    for (let i = 0; i < n; i++) {
      a.push(valueForIndex(i));
    }
    return a;
  }

  %PrepareFunctionForOptimization(buildArray);
  buildArray(10);
  buildArray(50);
  %OptimizeFunctionOnNextCall(buildArray);

  // Exercise LAB exhaustion / deferred runtime allocation path in AllocateRaw.
  for (let iter = 0; iter < 400; iter++) {
    let a = buildArray(200);
    assertEquals(200, a.length);
    assertSameDouble(-0.0, a[1]);
    assertTrue(Number.isNaN(a[4]));
    assertSameDouble(valueForIndex(199), a[199]);
  }

  // Exercise growth past GetMaxLengthForNewSpaceAllocation(PACKED_DOUBLE_ELEMENTS)
  // (> 16383 elements), forcing the runtime bailout path.
  let big = buildArray(20000);
  assertTrue(%HasDoubleElements(big));
  assertEquals(20000, big.length);
  for (let i = 0; i < 32; i++) {
    assertSameDouble(valueForIndex(i), big[i]);
  }
  assertSameDouble(valueForIndex(16382), big[16382]);
  assertSameDouble(valueForIndex(16383), big[16383]);
  assertSameDouble(valueForIndex(19999), big[19999]);
})();

// Exercise double slice copy across even/odd starts and lengths 0..19
// (including holes and special bit patterns).
(function testDoubleSliceCopy() {
  const packed = [];
  for (let i = 0; i < 30; i++) packed.push(valueForIndex(i));
  assertTrue(%HasDoubleElements(packed));
  assertFalse(%HasHoleyElements(packed));

  const holey = new Array(30);
  holey[0] = 1.5;
  delete holey[0];
  for (let i = 0; i < 30; i++) {
    if (i % 3 !== 0) holey[i] = valueForIndex(i);
  }
  assertTrue(%HasDoubleElements(holey));
  assertTrue(%HasHoleyElements(holey));

  for (const start of [0, 1, 2, 3]) {
    for (let count = 0; count <= 19; count++) {
      const ps = packed.slice(start, start + count);
      assertEquals(count, ps.length);
      for (let i = 0; i < count; i++) {
        assertSameDouble(valueForIndex(start + i), ps[i]);
      }
      const hs = holey.slice(start, start + count);
      assertEquals(count, hs.length);
      for (let i = 0; i < count; i++) {
        if ((start + i) % 3 === 0) {
          assertFalse(i in hs);
        } else {
          assertTrue(i in hs);
          assertSameDouble(valueForIndex(start + i), hs[i]);
        }
      }
    }
  }
})();
