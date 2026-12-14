// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev --maglev-truncation

// Tests Maglev int32 truncation propagation for StoreIntTypedArrayElement,
// StoreIntConstantTypedArrayElement, and StoreInt32DataViewElement:
//  - Non-clamped integer TypedArrays & DataView truncate ValueInput via ToInt32.
//  - Uint8ClampedArray must not truncate ValueInput (clamps & rounds to even).
//  - IndexInput must never be truncated (overflowing index must not wrap).

// 1. All non-clamped integer TypedArrays: overflowing Int32Add / Int32Sub /
//    RGBA packing truncates cleanly without deopting.
(function testNonClampedTypedArrayTruncation() {
  const kinds = [
    [Int8Array, (x) => (x << 24) >> 24],
    [Uint8Array, (x) => x & 0xff],
    [Int16Array, (x) => (x << 16) >> 16],
    [Uint16Array, (x) => x & 0xffff],
    [Int32Array, (x) => x | 0],
    [Uint32Array, (x) => x >>> 0],
  ];

  for (const [Ctor, mask] of kinds) {
    // Use `new Function` so each TypedArray kind gets its own monomorphic SFI
    // and FeedbackVector (otherwise polymorphic CheckMaps holds the value live
    // in its eager deopt frame). Use Smi-range inputs shifted left so inputs
    // stay 31-bit Smis while the addition overflows signed int32.
    const storeAdd = new Function('ta', 'i', 'a', 'b',
      `/* ${Ctor.name} */ ta[i] = ((a | 0) << 1) + (b | 0);`);
    const ta = new Ctor(8);
    %PrepareFunctionForOptimization(storeAdd);
    storeAdd(ta, 0, 1, 2);
    storeAdd(ta, 1, 10, 20);
    %OptimizeMaglevOnNextCall(storeAdd);

    // Overflowing Int32 sums must truncate without deopting.
    storeAdd(ta, 0, 0x3fffffff, 2);
    assertEquals(mask(0x80000000), ta[0]);
    assertMaglevved(storeAdd);

    storeAdd(ta, 1, -0x40000000, -1);
    assertEquals(mask(0x7fffffff), ta[1]);
    assertMaglevved(storeAdd);

    storeAdd(ta, 2, 0x3fffffff, 0x3fffffff);
    assertEquals(mask((0x7ffffffe + 0x3fffffff) | 0), ta[2]);
    assertMaglevved(storeAdd);

    // RGBA shift-and-add packing pattern (e.g. gaussian-blur convolveRGBA).
    const storeRgba = new Function('arr', 'idx', 'r', 'g', 'b', 'a',
      `/* ${Ctor.name} */ let rgba = ((r | 0) << 0) + ((g | 0) << 8) + ((b | 0) << 16) + ((a | 0) << 24);` +
      'arr[idx] = rgba;');
    %PrepareFunctionForOptimization(storeRgba);
    storeRgba(ta, 0, 1, 2, 3, 4);
    storeRgba(ta, 1, 10, 20, 30, 40);
    %OptimizeMaglevOnNextCall(storeRgba);

    // a = 255 -> (255 << 24) is -16777216; large b + a overflows int32.
    storeRgba(ta, 3, 0xff, 0xff, 0xff, 0xff);
    assertEquals(mask(0xffffffff), ta[3]);
    assertMaglevved(storeRgba);

    storeRgba(ta, 4, 0x3fffffff, 0x01000000, 0x00010000, 0x80);
    let ref = (((0x3fffffff << 0) + (0x01000000 << 8) +
                (0x00010000 << 16) + (0x80 << 24)) | 0);
    assertEquals(mask(ref), ta[4]);
    assertMaglevved(storeRgba);
  }
})();

// 2. Constant off-heap TypedArray (StoreIntConstantTypedArrayElement).
(function testConstantTypedArrayTruncation() {
  const constU32 = new Uint32Array(256);
  const constI16 = new Int16Array(256);

  function storeConstU32(i, a, b) {
    constU32[i] = ((a | 0) << 1) + (b | 0);
  }
  function storeConstI16(i, a, b) {
    constI16[i] = ((a | 0) << 1) - (b | 0);
  }

  %PrepareFunctionForOptimization(storeConstU32);
  storeConstU32(0, 5, 7);
  storeConstU32(1, 10, 20);
  %OptimizeMaglevOnNextCall(storeConstU32);
  storeConstU32(2, 0x3fffffff, 3);
  assertEquals(0x80000001, constU32[2]);
  assertMaglevved(storeConstU32);

  %PrepareFunctionForOptimization(storeConstI16);
  storeConstI16(0, 10, 3);
  storeConstI16(1, 20, 5);
  %OptimizeMaglevOnNextCall(storeConstI16);
  storeConstI16(2, -0x40000000, 1);
  // (-0x40000000 << 1) - 1 wraps in int32 to 0x7fffffff -> int16(0xffff) = -1.
  assertEquals(-1, constI16[2]);
  assertMaglevved(storeConstI16);
})();

// 3. DataView integer setters (StoreInt32DataViewElement).
(function testDataViewTruncation() {
  const dv = new DataView(new ArrayBuffer(32));

  function writeI8(view, a, b) {
    view.setInt8(0, ((a | 0) << 1) + (b | 0));
  }
  function writeU8(view, a, b) {
    view.setUint8(1, ((a | 0) << 1) + (b | 0));
  }
  function writeI16(view, a, b) {
    view.setInt16(2, ((a | 0) << 1) + (b | 0), true);
  }
  function writeU16(view, a, b) {
    view.setUint16(4, ((a | 0) << 1) + (b | 0), true);
  }
  function writeI32(view, a, b) {
    view.setInt32(8, ((a | 0) << 1) + (b | 0), true);
  }
  function writeU32(view, a, b) {
    view.setUint32(12, ((a | 0) << 1) + (b | 0), true);
  }

  for (const fn of [writeI8, writeU8, writeI16, writeU16, writeI32, writeU32]) {
    %PrepareFunctionForOptimization(fn);
    fn(dv, 1, 2);
    fn(dv, 3, 4);
    %OptimizeMaglevOnNextCall(fn);
    fn(dv, 0x3fffffff, 4);
    assertMaglevved(fn);
  }
  assertEquals(0x02, dv.getInt8(0));
  assertEquals(0x02, dv.getUint8(1));
  assertEquals(0x0002, dv.getInt16(2, true));
  assertEquals(0x0002, dv.getUint16(4, true));
  assertEquals(-0x7ffffffe, dv.getInt32(8, true));
  assertEquals(0x80000002, dv.getUint32(12, true));

  // Also test negative low byte (0x7ffffffe + 0x82 = 0x80000080 -> int8 -128).
  writeI8(dv, 0x3fffffff, 0x82);
  writeU8(dv, 0x3fffffff, 0x82);
  assertEquals(-128, dv.getInt8(0));
  assertEquals(0x80, dv.getUint8(1));
  assertMaglevved(writeI8);
  assertMaglevved(writeU8);
})();

// 4. Edge values (-1, 256, 0.5, 1.5, 2.5, NaN, Infinity, 2^32+1, 2^53+1)
//    for all integer TypedArrays vs Uint8ClampedArray.
(function testEdgeValuesAllKinds() {
  const edgeValues = [
    -1, 0, 0.5, 1.5, 2.5, 3.5, 255, 256, -0.5, -1.5,
    NaN, Infinity, -Infinity, 2 ** 32 + 1, -(2 ** 32) - 1, 2 ** 53 + 1,
  ];

  const nonClampedCtors = [
    Int8Array, Uint8Array, Int16Array, Uint16Array, Int32Array, Uint32Array,
  ];
  for (const Ctor of nonClampedCtors) {
    const storeVal = new Function('ta', 'i', 'v', `/* ${Ctor.name} */ ta[i] = v;`);
    const ta = new Ctor(edgeValues.length);
    const ref = new Ctor(edgeValues.length);
    for (let i = 0; i < edgeValues.length; i++) ref[i] = edgeValues[i];

    %PrepareFunctionForOptimization(storeVal);
    storeVal(ta, 0, 1);
    storeVal(ta, 1, 2.5);
    %OptimizeMaglevOnNextCall(storeVal);

    for (let i = 0; i < edgeValues.length; i++) {
      storeVal(ta, i, edgeValues[i]);
      assertEquals(ref[i], ta[i]);
    }
  }
})();

// 5. Uint8ClampedArray must not truncate ValueInput.
(function testUint8ClampedNeverTruncates() {
  // 5a. Overflowing Int32 add/sub must clamp to 255 / 0, NEVER wrap via int32!
  function storeClampedAdd(ta, i, a, b) {
    ta[i] = ((a | 0) << 1) + (b | 0);
  }
  const u8c = new Uint8ClampedArray(16);
  %PrepareFunctionForOptimization(storeClampedAdd);
  storeClampedAdd(u8c, 0, 10, 20);
  storeClampedAdd(u8c, 1, 50, 60);
  %OptimizeMaglevOnNextCall(storeClampedAdd);

  // 0x7ffffffe + 2 = +2147483648 -> MUST clamp to 255 (if truncated to
  // -2147483648 it would wrongly clamp to 0!).
  storeClampedAdd(u8c, 0, 0x3fffffff, 2);
  assertEquals(255, u8c[0]);

  // -0x80000000 + -1 = -2147483649 -> MUST clamp to 0 (if truncated to
  // +2147483647 it would wrongly clamp to 255!).
  storeClampedAdd(u8c, 1, -0x40000000, -1);
  assertEquals(0, u8c[1]);

  // Constant off-heap Uint8ClampedArray MUST also never truncate.
  const constClamped = new Uint8ClampedArray(256);
  function storeConstClampedAdd(i, a, b) {
    constClamped[i] = ((a | 0) << 1) + (b | 0);
  }
  %PrepareFunctionForOptimization(storeConstClampedAdd);
  storeConstClampedAdd(0, 1, 2);
  storeConstClampedAdd(1, 3, 4);
  %OptimizeMaglevOnNextCall(storeConstClampedAdd);

  storeConstClampedAdd(0, 0x3fffffff, 2);
  assertEquals(255, constClamped[0]);
  storeConstClampedAdd(1, -0x40000000, -1);
  assertEquals(0, constClamped[1]);

  // 5b. Float clamping & round-half-to-even semantics must be exact.
  function storeClampedFloat(ta, i, a, b) {
    ta[i] = a + b;
  }
  %PrepareFunctionForOptimization(storeClampedFloat);
  storeClampedFloat(u8c, 0, 1.0, 2.0);
  storeClampedFloat(u8c, 1, 0.25, 0.25);
  %OptimizeMaglevOnNextCall(storeClampedFloat);

  const clampedCases = [
    [-1, 0, 0],
    [256, 0, 255],
    [0.25, 0.25, 0],     // 0.5 -> round-to-even 0
    [1.0, 0.5, 2],       // 1.5 -> round-to-even 2
    [2.0, 0.5, 2],       // 2.5 -> round-to-even 2
    [3.0, 0.5, 4],       // 3.5 -> round-to-even 4
    [NaN, 0, 0],
    [Infinity, 0, 255],
    [-Infinity, 0, 0],
    [2 ** 32, 1, 255],
    [2 ** 53, 1, 255],
  ];
  for (let i = 0; i < clampedCases.length; i++) {
    const [a, b, expected] = clampedCases[i];
    storeClampedFloat(u8c, i, a, b);
    assertEquals(expected, u8c[i]);
  }
})();

// 6. IndexInput must never be truncated.
(function testIndexNeverTruncates() {
  function storeAtSumIndex(ta, a, b, c, val) {
    let idx = ((a | 0) << 1) + ((b | 0) << 1) + (c | 0);
    ta[idx] = val;
  }
  const ta = new Uint32Array([42, 43, 44, 45]);
  %PrepareFunctionForOptimization(storeAtSumIndex);
  storeAtSumIndex(ta, 0, 1, 0, 99);
  storeAtSumIndex(ta, 1, 0, 1, 100);
  %OptimizeMaglevOnNextCall(storeAtSumIndex);

  // 0x7ffffffe + 0x7ffffffe + 4 === 2^32 (out of bounds!), which would wrap to
  // 0 if IndexInput were wrongly truncated to Int32!
  ta[0] = 42;
  storeAtSumIndex(ta, 0x3fffffff, 0x3fffffff, 4, 0xdeadbeef);
  assertEquals(42, ta[0]);
})();
