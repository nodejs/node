// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax --expose-gc --turbolev --turbofan

// Test PACKED_SMI_ELEMENTS across various lengths (0, 1..9, 16, 17, 52, 100,
// 101, 130) covering empty, inline MoveElements loop+tails, and left-trim
// runtime fallback.
(function testPackedSmi() {
  function shiftSmi(a) {
    return a.shift();
  }
  %PrepareFunctionForOptimization(shiftSmi);
  assertEquals(1, shiftSmi([1, 2, 3]));
  assertEquals(undefined, shiftSmi([]));
  %OptimizeFunctionOnNextCall(shiftSmi);

  for (const len of [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 16, 17, 52, 100, 101, 130]) {
    const a = [];
    for (let i = 0; i < len; i++) a.push(i + 10);
    const first = shiftSmi(a);
    if (len === 0) {
      assertEquals(undefined, first);
      assertEquals(0, a.length);
    } else {
      assertEquals(10, first);
      assertEquals(len - 1, a.length);
      for (let i = 0; i < len - 1; i++) {
        assertEquals(i + 11, a[i]);
      }
    }
  }
  assertOptimized(shiftSmi);
})();

// Test HOLEY_SMI_ELEMENTS.
(function testHoleySmi() {
  function shiftHoleySmi(a) {
    return a.shift();
  }
  %PrepareFunctionForOptimization(shiftHoleySmi);
  const a0 = [1, , 3];
  assertEquals(1, shiftHoleySmi(a0));
  assertEquals(undefined, shiftHoleySmi(a0));
  assertEquals(3, shiftHoleySmi(a0));
  %OptimizeFunctionOnNextCall(shiftHoleySmi);

  const a = [, 2, , 4, 5, 6, 7, 8, 9];
  assertEquals(undefined, shiftHoleySmi(a));
  assertEquals(2, shiftHoleySmi(a));
  assertEquals(undefined, shiftHoleySmi(a));
  assertEquals(4, shiftHoleySmi(a));
  assertEquals([5, 6, 7, 8, 9], a);
  assertOptimized(shiftHoleySmi);
})();

// Test PACKED_ELEMENTS (including strings / objects and > kMaxCopyElements).
(function testPackedObject() {
  function shiftObj(a) {
    return a.shift();
  }
  %PrepareFunctionForOptimization(shiftObj);
  assertEquals('a', shiftObj(['a', 'b', 'c']));
  %OptimizeFunctionOnNextCall(shiftObj);

  for (const len of [0, 1, 2, 3, 4, 5, 7, 8, 9, 52, 100, 101, 120]) {
    const a = ['init'];
    a.pop();
    for (let i = 0; i < len; i++) a.push('s' + i);
    const first = shiftObj(a);
    if (len === 0) {
      assertEquals(undefined, first);
      assertEquals(0, a.length);
    } else {
      assertEquals('s0', first);
      assertEquals(len - 1, a.length);
      for (let i = 0; i < len - 1; i++) {
        assertEquals('s' + (i + 1), a[i]);
      }
    }
  }
  assertOptimized(shiftObj);
})();

// Test HOLEY_ELEMENTS and right-trimming fallback.
(function testHoleyObjectAndRightTrim() {
  function shiftObj(a) {
    return a.shift();
  }
  %PrepareFunctionForOptimization(shiftObj);
  const init = ['a', , 'c'];
  assertEquals('a', shiftObj(init));
  %OptimizeFunctionOnNextCall(shiftObj);

  const a = new Array(80);
  a[0] = 'x';
  a[1] = 'y';
  a[2] = 'z';
  a.length = 5;
  assertEquals('x', shiftObj(a));
  assertEquals('y', shiftObj(a));
  assertEquals('z', shiftObj(a));
  assertEquals(undefined, shiftObj(a));
  assertEquals(undefined, shiftObj(a));
  assertEquals(0, a.length);
  assertOptimized(shiftObj);
})();

// Test PACKED_DOUBLE_ELEMENTS and HOLEY_DOUBLE_ELEMENTS.
(function testDoubleElements() {
  function shiftDouble(a) {
    return a.shift();
  }
  %PrepareFunctionForOptimization(shiftDouble);
  assertEquals(1.5, shiftDouble([1.5, 2.5, 3.5]));
  %OptimizeFunctionOnNextCall(shiftDouble);

  for (const len of
           [0, 1, 2, 3, 4, 5, 9, 16, 17, 18, 52, 101, 102, 130]) {
    const a = [1.5];
    a.pop();
    for (let i = 0; i < len; i++) a.push(i + 0.5);
    const first = shiftDouble(a);
    if (len === 0) {
      assertEquals(undefined, first);
    } else {
      assertEquals(0.5, first);
      assertEquals(len - 1, a.length);
      for (let i = 0; i < len - 1; i++) {
        assertEquals(i + 1.5, a[i]);
      }
    }
  }
  assertOptimized(shiftDouble);

  function shiftHoleyDouble(a) {
    return a.shift();
  }
  %PrepareFunctionForOptimization(shiftHoleyDouble);
  const h0 = [1.5, , 3.5];
  assertEquals(1.5, shiftHoleyDouble(h0));
  assertEquals(undefined, shiftHoleyDouble(h0));
  %OptimizeFunctionOnNextCall(shiftHoleyDouble);

  const h = [, 2.5, , 4.5, 5.5];
  assertEquals(undefined, shiftHoleyDouble(h));
  assertEquals(2.5, shiftHoleyDouble(h));
  assertEquals(undefined, shiftHoleyDouble(h));
  assertEquals(4.5, shiftHoleyDouble(h));
  assertEquals([5.5], h);
  assertOptimized(shiftHoleyDouble);
})();

// Test COW backing store.
(function testCowArray() {
  function shiftCow() {
    const a = [1, 2, 3, 4, 5];
    return [a.shift(), a.length, a[0], a[3]];
  }
  %PrepareFunctionForOptimization(shiftCow);
  assertEquals([1, 4, 2, 5], shiftCow());
  assertEquals([1, 4, 2, 5], shiftCow());
  %OptimizeFunctionOnNextCall(shiftCow);
  assertEquals([1, 4, 2, 5], shiftCow());
  assertEquals([1, 4, 2, 5], shiftCow());
  assertOptimized(shiftCow);
})();

// Test polymorphic Smi + Object (FastArrayShiftObject) and mixed Double +
// Object (bails out to ArrayPrototypeShift).
(function testPolymorphic() {
  function shiftSmiOrObj(a) {
    return a.shift();
  }
  %PrepareFunctionForOptimization(shiftSmiOrObj);
  assertEquals(1, shiftSmiOrObj([1, 2, 3]));
  assertEquals('a', shiftSmiOrObj(['a', 'b', 'c']));
  assertEquals(1, shiftSmiOrObj([1, 2, 3]));
  assertEquals('a', shiftSmiOrObj(['a', 'b', 'c']));
  %OptimizeFunctionOnNextCall(shiftSmiOrObj);
  assertEquals(10, shiftSmiOrObj([10, 20]));
  assertEquals('x', shiftSmiOrObj(['x', 'y']));
  assertOptimized(shiftSmiOrObj);

  function shiftMixed(a) {
    return a.shift();
  }
  %PrepareFunctionForOptimization(shiftMixed);
  assertEquals(1.5, shiftMixed([1.5, 2.5]));
  assertEquals('a', shiftMixed(['a', 'b']));
  assertEquals(1.5, shiftMixed([1.5, 2.5]));
  assertEquals('a', shiftMixed(['a', 'b']));
  %OptimizeFunctionOnNextCall(shiftMixed);
  assertEquals(3.5, shiftMixed([3.5, 4.5]));
  assertEquals('z', shiftMixed(['z', 'w']));
  assertOptimized(shiftMixed);
})();

// Test old-space backing stores, where elements are moved one by one.
(function testOldSpace() {
  function shiftOldSmi(a) {
    return a.shift();
  }
  function shiftOldObject(a) {
    return a.shift();
  }
  %PrepareFunctionForOptimization(shiftOldSmi);
  %PrepareFunctionForOptimization(shiftOldObject);
  assertEquals(1, shiftOldSmi([1, 2, 3]));
  assertEquals('a', shiftOldObject(['a', 'b', 'c']));
  %OptimizeFunctionOnNextCall(shiftOldSmi);
  %OptimizeFunctionOnNextCall(shiftOldObject);

  const smis = [];
  const objects = [];
  for (let i = 0; i < 20; i++) {
    smis.push(i);
    objects.push('s' + i);
  }
  gc();
  gc();
  assertFalse(%InYoungGeneration(smis));
  assertFalse(%InYoungGeneration(objects));
  for (let i = 0; i < 20; i++) {
    assertEquals(i, shiftOldSmi(smis));
    assertEquals('s' + i, shiftOldObject(objects));
    assertEquals(19 - i, smis.length);
    assertEquals(19 - i, objects.length);
    for (let j = 0; j < smis.length; j++) {
      assertEquals(i + 1 + j, smis[j]);
      assertEquals('s' + (i + 1 + j), objects[j]);
    }
  }
  assertOptimized(shiftOldSmi);
  assertOptimized(shiftOldObject);
})();

// Test non-resizable array (frozen / read-only length) throws TypeError.
(function testFrozenArray() {
  function shiftAny(a) {
    return a.shift();
  }
  %PrepareFunctionForOptimization(shiftAny);
  assertEquals(1, shiftAny([1, 2]));
  %OptimizeFunctionOnNextCall(shiftAny);
  assertEquals(1, shiftAny([1, 2]));
  const frozen = Object.freeze([1, 2]);
  assertThrows(() => shiftAny(frozen), TypeError);
  const frozenEmpty = Object.freeze([]);
  assertThrows(() => shiftAny(frozenEmpty), TypeError);
})();

// Test NoElementsProtector invalidation.
(function testPrototypeElement() {
  function shiftHoley(a) {
    return a.shift();
  }
  %PrepareFunctionForOptimization(shiftHoley);
  assertEquals(undefined, shiftHoley([, 1, 2]));
  %OptimizeFunctionOnNextCall(shiftHoley);
  assertEquals(undefined, shiftHoley([, 1, 2]));
  Array.prototype[0] = 'proto';
  try {
    assertEquals('proto', shiftHoley([, 1, 2]));
  } finally {
    delete Array.prototype[0];
  }
})();

// Test packed arrays with an invalidated NoElementsProtector.
(function testPackedWithPrototypeElement() {
  function shiftPacked(a) {
    return a.shift();
  }
  %PrepareFunctionForOptimization(shiftPacked);
  assertEquals(1, shiftPacked([1, 2]));
  %OptimizeFunctionOnNextCall(shiftPacked);
  Array.prototype[0] = 'proto';
  try {
    const a = [1, 2];
    assertEquals(1, shiftPacked(a));
    assertEquals(2, shiftPacked(a));
    assertEquals('proto', a[0]);
    assertEquals(undefined, shiftPacked(a));
  } finally {
    delete Array.prototype[0];
  }
})();
