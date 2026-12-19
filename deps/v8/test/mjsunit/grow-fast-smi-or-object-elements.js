// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --expose-gc

// Test PACKED_SMI_ELEMENTS growth via optimized keyed store. Growth copies the
// old capacity, which takes few distinct values for arrays built by push.
(function testPackedSmiGrowth() {
  function store(arr, idx, val) {
    arr[idx] = val;
  }

  %PrepareFunctionForOptimization(store);
  let warmup = [0];
  for (let i = 1; i < 40; i++) store(warmup, i, i * 3 - 7);
  %OptimizeFunctionOnNextCall(store);
  store(warmup, 40, 113);

  for (const initLen of [0, 1, 17, 65]) {
    let arr = [];
    for (let i = 0; i < initLen; i++) arr.push(i * 5 - 11);
    assertTrue(%HasSmiElements(arr));
    assertFalse(%HasHoleyElements(arr));

    const targetLen = initLen + 70;
    for (let i = initLen; i < targetLen; i++) {
      store(arr, i, i * 5 - 11);
    }
    assertTrue(%HasSmiElements(arr));
    assertFalse(%HasHoleyElements(arr));
    assertEquals(targetLen, arr.length);

    for (let i = 0; i < targetLen; i++) {
      assertEquals(i * 5 - 11, arr[i], `packed smi initLen=${initLen} i=${i}`);
    }
  }
})();

// Test HOLEY_SMI_ELEMENTS growth preserving holes and values. new Array(n) has
// capacity n, so the lengths cover every remainder modulo 4 for zero, one and
// several iterations of the 4-element copy loop.
(function testHoleySmiGrowth() {
  function storeHoley(arr, idx, val) {
    arr[idx] = val;
  }

  %PrepareFunctionForOptimization(storeHoley);
  let warmup = [1, , 3];
  for (let i = 3; i < 40; i += 2) storeHoley(warmup, i, i);
  %OptimizeFunctionOnNextCall(storeHoley);
  storeHoley(warmup, 41, 41);

  const patterns = [
    i => i % 2 === 1,
    i => i < 3 || i > 58,
  ];

  for (let p = 0; p < patterns.length; p++) {
    const isHole = patterns[p];
    for (const initLen of
             [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 33,
              64, 65]) {
      let arr = new Array(initLen);
      for (let i = 0; i < initLen; i++) {
        if (!isHole(i)) arr[i] = i * 7 + 1;
      }
      if (initLen === 0) {
        arr[1] = 8;
        delete arr[1];
        arr.length = 0;
      }
      assertTrue(%HasSmiElements(arr));
      assertTrue(%HasHoleyElements(arr));

      const gap1 = initLen + 1;
      const gap2 = initLen + 19;
      const gap3 = initLen + 67;
      storeHoley(arr, gap1, gap1 * 7 + 1);
      storeHoley(arr, gap2, gap2 * 7 + 1);
      storeHoley(arr, gap3, gap3 * 7 + 1);

      assertTrue(%HasSmiElements(arr));
      assertTrue(%HasHoleyElements(arr));
      assertEquals(gap3 + 1, arr.length);

      for (let i = 0; i < initLen; i++) {
        if (isHole(i)) {
          assertFalse(i in arr, `holey smi p=${p} initLen=${initLen} i=${i}`);
          assertEquals(undefined, arr[i]);
        } else {
          assertTrue(i in arr, `holey smi elem p=${p} initLen=${initLen} i=${i}`);
          assertEquals(i * 7 + 1, arr[i]);
        }
      }
      assertFalse(initLen in arr);
      assertEquals(gap1 * 7 + 1, arr[gap1]);
      assertFalse((gap1 + 1) in arr);
      assertEquals(gap2 * 7 + 1, arr[gap2]);
      assertEquals(gap3 * 7 + 1, arr[gap3]);
    }
  }
})();

// Test PACKED_ELEMENTS and HOLEY_ELEMENTS with mixed heap objects, undefined,
// null, Smis, and GC verification.
(function testObjectElementsGrowthAndGC() {
  function storeObj(arr, idx, val) {
    arr[idx] = val;
  }

  %PrepareFunctionForOptimization(storeObj);
  let warmup = [{v: 0}];
  for (let i = 1; i < 40; i++) storeObj(warmup, i, {v: i});
  %OptimizeFunctionOnNextCall(storeObj);
  storeObj(warmup, 40, {v: 40});

  const sym = Symbol('tag');
  function makeVal(i) {
    switch (i % 6) {
      case 0: return {id: i};
      case 1: return 'str_' + i;
      case 2: return i;
      case 3: return undefined;
      case 4: return null;
      case 5: return sym;
    }
  }

  for (const initLen of [0, 1, 17, 65]) {
    let arr = [{init: true}];
    arr.pop();
    const expected = [];
    for (let i = 0; i < initLen; i++) {
      const v = makeVal(i);
      arr.push(v);
      expected.push(v);
    }
    assertTrue(%HasObjectElements(arr));
    assertFalse(%HasHoleyElements(arr));

    const targetLen = initLen + 65;
    for (let i = initLen; i < targetLen; i++) {
      const v = makeVal(i);
      storeObj(arr, i, v);
      expected.push(v);
    }

    gc();

    assertTrue(%HasObjectElements(arr));
    assertFalse(%HasHoleyElements(arr));
    assertEquals(targetLen, arr.length);
    for (let i = 0; i < targetLen; i++) {
      assertTrue(i in arr);
      assertSame(expected[i], arr[i], `packed obj initLen=${initLen} i=${i}`);
    }
  }

  // Holey object elements: distinguish explicit undefined from true holes.
  function storeHoleyObj(arr, idx, val) {
    arr[idx] = val;
  }
  %PrepareFunctionForOptimization(storeHoleyObj);
  let hw = [{a: 0}, , undefined];
  for (let i = 3; i < 40; i += 2) storeHoleyObj(hw, i, {a: i});
  %OptimizeFunctionOnNextCall(storeHoleyObj);
  storeHoleyObj(hw, 41, {a: 41});

  for (const initLen of [0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 33, 64, 65]) {
    let arr = new Array(initLen);
    const expected = new Map();
    for (let i = 0; i < initLen; i++) {
      if (i % 3 !== 0) {
        const v = makeVal(i);
        arr[i] = v;
        expected.set(i, v);
      }
    }
    // Ensure HOLEY_ELEMENTS.
    storeHoleyObj(arr, initLen + 2, {marker: initLen});
    expected.set(initLen + 2, arr[initLen + 2]);
    storeHoleyObj(arr, initLen + 35, undefined);
    expected.set(initLen + 35, undefined);
    storeHoleyObj(arr, initLen + 70, 'end_' + initLen);
    expected.set(initLen + 70, 'end_' + initLen);

    assertTrue(%HasObjectElements(arr));
    assertTrue(%HasHoleyElements(arr));
    for (let i = 0; i <= initLen + 70; i++) {
      if (expected.has(i)) {
        assertTrue(i in arr, `expected present initLen=${initLen} i=${i}`);
        assertSame(expected.get(i), arr[i]);
      } else {
        assertFalse(i in arr, `expected hole initLen=${initLen} i=${i}`);
        assertEquals(undefined, arr[i]);
      }
    }
  }
  gc();
})();

// Test FillFixedArrayWithValue (hole fills) across all lengths 0..20, around
// the regular / large object size boundary, and large growth via push.
(function testFillAndLargeGrowth() {
  for (let len = 0; len <= 20; len++) {
    const a = new Array(len);
    assertEquals(len, a.length);
    for (let i = 0; i < len; i++) {
      assertFalse(i in a, `new Array(${len})[${i}] must be hole`);
    }
  }

  // Spreading a string allocates the array inline. With pointer compression,
  // lengths 32763..32766 allocate the elements separately from the JSArray
  // but still as a regular object; larger ones are large objects. The minor
  // GCs and the padding object vary the alignment of the regular-object
  // elements.
  function spread(string, pad) {
    const padding = pad ? {a: 0, b: 0} : null;
    const a = [...string];
    assertEquals(string.length, a.length);
    assertEquals('x', a[0]);
    assertEquals('x', a[a.length - 1]);
  }
  for (const len of [32762, 32763, 40001]) {
    const string = %FlattenString('x'.repeat(len));
    gc();
    for (const pad of [false, true, false]) {
      gc({type: 'minor'});
      spread(string, pad);
    }
  }

  // Push growth in optimized code, up to large object space.
  function buildArray(n) {
    const a = [];
    for (let i = 0; i < n; i++) a.push(i);
    return a;
  }
  %PrepareFunctionForOptimization(buildArray);
  buildArray(10);
  buildArray(50);
  %OptimizeFunctionOnNextCall(buildArray);

  const small = buildArray(200);
  assertEquals(200, small.length);
  assertEquals(0, small[0]);
  assertEquals(199, small[199]);

  const big = buildArray(40000);
  assertTrue(%HasSmiElements(big));
  assertEquals(40000, big.length);
  for (let i = 0; i < 65; i++) assertEquals(i, big[i]);
  assertEquals(32765, big[32765]);
  assertEquals(32766, big[32766]);
  assertEquals(39999, big[39999]);
  gc();
})();
