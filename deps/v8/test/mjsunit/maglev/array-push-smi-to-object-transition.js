// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax --maglev --turbolev --turbofan --verify-heap

// Helper to run a test function builder under both Maglev and Turbolev,
// verifying the function stays optimized across Smi -> Object transitions.
function testBothTiers(makeFn, warmup, testOptimized) {
  {
    const fn = makeFn();
    %PrepareFunctionForOptimization(fn);
    warmup(fn);
    %OptimizeMaglevOnNextCall(fn);
    testOptimized(fn, () => assertMaglevved(fn));
  }
  {
    const fn = makeFn();
    %PrepareFunctionForOptimization(fn);
    warmup(fn);
    %OptimizeFunctionOnNextCall(fn);
    testOptimized(fn, () => assertOptimized(fn));
  }
}

// 1. Empty [] (PACKED_SMI_ELEMENTS) pushed with a statically known object.
testBothTiers(
  () => function pushKnownObj(arr, v) {
    return arr.push({ v });
  },
  (fn) => {
    // Warm up with both PACKED_ELEMENTS and PACKED_SMI_ELEMENTS feedback.
    // Use separate literals from testOptimized so Ignition's AllocationSite
    // tracking does not pre-transition test arrays to PACKED_ELEMENTS.
    assertEquals(2, fn([{ v: 0 }], 1));
    assertEquals(3, fn([1, 2], 2));
  },
  (fn, assertOpt) => {
    const smiArr = [1, 2];
    assertTrue(%HasSmiElements(smiArr));
    assertEquals(3, fn(smiArr, 2));
    assertOpt();
    assertTrue(%HasObjectElements(smiArr));
    assertTrue(%HasPackedElements(smiArr));
    assertEquals(2, smiArr[2].v);

    // Empty literal [] starts as PACKED_SMI_ELEMENTS and transitions in-place.
    const empty = [];
    assertTrue(%HasSmiElements(empty));
    assertEquals(1, fn(empty, 42));
    assertOpt();
    assertTrue(%HasObjectElements(empty));
    assertTrue(%HasPackedElements(empty));
    assertEquals(42, empty[0].v);

    // Second push on the already-transitioned array.
    assertEquals(2, fn(empty, 43));
    assertOpt();
    assertEquals(43, empty[1].v);
  }
);

// 2. Mixed Smi + Object with unknown argument type: Smi keeps Smi elements,
//    Object transitions in-place without deopting, HeapNumber deopts.
testBothTiers(
  () => function pushMixed(arr, x) {
    return arr.push(x);
  },
  (fn) => {
    fn([{}], {});
    fn([1, 2], 3);
  },
  (fn, assertOpt) => {
    const smiArr = [1, 2];
    assertTrue(%HasSmiElements(smiArr));

    // Pushing a Smi keeps PACKED_SMI_ELEMENTS.
    assertEquals(3, fn(smiArr, 4));
    assertOpt();
    assertTrue(%HasSmiElements(smiArr));
    assertEquals(4, smiArr[2]);

    // Pushing an object transitions to PACKED_ELEMENTS without deopting.
    const o = { a: 7 };
    assertEquals(4, fn(smiArr, o));
    assertOpt();
    assertTrue(%HasObjectElements(smiArr));
    assertTrue(%HasPackedElements(smiArr));
    assertSame(o, smiArr[3]);

    // Pushing a HeapNumber (double / -0) onto a Smi array deopts and
    // transitions to Double elements, as in the interpreter. Use Array.of
    // rather than a literal: the transition in the first testBothTiers run
    // would otherwise update the literal's AllocationSite, and the second
    // run would start with Double elements.
    const smiArr2 = Array.of(10);
    assertTrue(%HasSmiElements(smiArr2));
    assertEquals(2, fn(smiArr2, 1.5));
    assertTrue(%HasDoubleElements(smiArr2));
    assertEquals(1.5, smiArr2[1]);

    const smiArr3 = Array.of(10);
    assertTrue(%HasSmiElements(smiArr3));
    assertEquals(2, fn(smiArr3, -0.0));
    assertTrue(%HasDoubleElements(smiArr3));
    assertTrue(Object.is(-0.0, smiArr3[1]));
  }
);

// 3a. Holey Smi -> Holey Object ({HOLEY_SMI_ELEMENTS, HOLEY_ELEMENTS}):
//     must preserve holeyness (never transition to PACKED_ELEMENTS).
testBothTiers(
  () => function pushHoleyOnly(arr, x) {
    return arr.push(x);
  },
  (fn) => {
    fn([{}, , {}], 1);
    fn([1, , 3], 4);
  },
  (fn, assertOpt) => {
    const holeySmi = [1, , 3];
    assertTrue(%HasSmiElements(holeySmi));
    assertTrue(%HasHoleyElements(holeySmi));

    // Pushing a Smi keeps HOLEY_SMI_ELEMENTS.
    assertEquals(4, fn(holeySmi, 4));
    assertOpt();
    assertTrue(%HasSmiElements(holeySmi));
    assertTrue(%HasHoleyElements(holeySmi));

    // Transition HOLEY_SMI -> HOLEY_ELEMENTS (must NOT become packed!).
    const hObj = { tag: "h" };
    assertEquals(5, fn(holeySmi, hObj));
    assertOpt();
    assertTrue(%HasObjectElements(holeySmi));
    assertTrue(%HasHoleyElements(holeySmi));
    assertFalse(1 in holeySmi);
    assertEquals(undefined, holeySmi[1]);
    assertSame(hObj, holeySmi[4]);
  }
);

// 3b. Mixed packed + holey Smi maps ({PACKED_SMI, HOLEY_SMI, PACKED, HOLEY}):
//     must transition PACKED_SMI -> PACKED and HOLEY_SMI -> HOLEY independently.
//     Warm up most-general maps first so LoadIC retains all 4 maps.
testBothTiers(
  () => function pushHoleyAndPacked(arr, x) {
    return arr.push(x);
  },
  (fn) => {
    fn([{}, , {}], 1);
    fn([{}], 1);
    fn([1, , 3], 4);
    fn([1, 2], 3);
  },
  (fn, assertOpt) => {
    const packedSmi = [1, 2];
    const holeySmi = [1, , 3];
    assertTrue(%HasSmiElements(packedSmi));
    assertFalse(%HasHoleyElements(packedSmi));
    assertTrue(%HasSmiElements(holeySmi));
    assertTrue(%HasHoleyElements(holeySmi));

    // Pushing a Smi keeps both maps as Smi (and preserves packed/holey).
    assertEquals(3, fn(packedSmi, 3));
    assertEquals(4, fn(holeySmi, 4));
    assertOpt();
    assertTrue(%HasSmiElements(packedSmi));
    assertFalse(%HasHoleyElements(packedSmi));
    assertTrue(%HasSmiElements(holeySmi));
    assertTrue(%HasHoleyElements(holeySmi));

    // Transition PACKED_SMI -> PACKED_ELEMENTS.
    const pObj = { tag: "p" };
    assertEquals(4, fn(packedSmi, pObj));
    assertOpt();
    assertTrue(%HasObjectElements(packedSmi));
    assertTrue(%HasPackedElements(packedSmi));
    assertSame(pObj, packedSmi[3]);

    // Transition HOLEY_SMI -> HOLEY_ELEMENTS (must NOT become packed!).
    const hObj = { tag: "h" };
    assertEquals(5, fn(holeySmi, hObj));
    assertOpt();
    assertTrue(%HasObjectElements(holeySmi));
    assertTrue(%HasHoleyElements(holeySmi));
    assertFalse(1 in holeySmi);
    assertEquals(undefined, holeySmi[1]);
    assertSame(hObj, holeySmi[4]);
  }
);

// 4. Multi-arg push(1, {}) with a statically known non-Smi second argument.
testBothTiers(
  () => function pushMultiStatic(arr, v) {
    return arr.push(1, { v });
  },
  (fn) => {
    fn([{}], 0);
    fn([10], 1);
  },
  (fn, assertOpt) => {
    const smiArr = [10];
    assertTrue(%HasSmiElements(smiArr));
    assertEquals(3, fn(smiArr, 99));
    assertOpt();
    assertTrue(%HasObjectElements(smiArr));
    assertEquals(10, smiArr[0]);
    assertEquals(1, smiArr[1]);
    assertEquals(99, smiArr[2].v);

    const empty = [];
    assertTrue(%HasSmiElements(empty));
    assertEquals(2, fn(empty, 123));
    assertOpt();
    assertTrue(%HasObjectElements(empty));
    assertEquals(1, empty[0]);
    assertEquals(123, empty[1].v);
  }
);

// 5. Multi-arg push(x, y) with unknown arguments.
testBothTiers(
  () => function pushMultiDynamic(arr, x, y) {
    return arr.push(x, y);
  },
  (fn) => {
    fn([{}], 1, 2);
    fn([1], 2, 3);
  },
  (fn, assertOpt) => {
    const s1 = [1];
    assertTrue(%HasSmiElements(s1));
    assertEquals(3, fn(s1, 2, 3));
    assertOpt();
    assertTrue(%HasSmiElements(s1));

    // Second arg non-Smi -> transitions.
    const s2 = [1];
    assertTrue(%HasSmiElements(s2));
    const o2 = { k: 2 };
    assertEquals(3, fn(s2, 2, o2));
    assertOpt();
    assertTrue(%HasObjectElements(s2));
    assertEquals(2, s2[1]);
    assertSame(o2, s2[2]);

    // First arg non-Smi -> transitions.
    const s3 = [1];
    assertTrue(%HasSmiElements(s3));
    const o3 = { k: 3 };
    assertEquals(3, fn(s3, o3, 4));
    assertOpt();
    assertTrue(%HasObjectElements(s3));
    assertSame(o3, s3[1]);
    assertEquals(4, s3[2]);
  }
);

// 6. COW Smi array literal pushed with an object must not corrupt template.
testBothTiers(
  () => function pushCow(arr, x) {
    return arr.push(x);
  },
  (fn) => {
    fn([{}], {});
    fn([1, 2, 3], 4);
  },
  (fn, assertOpt) => {
    function makeCow() { return [1, 2, 3]; }
    const cow = makeCow();
    assertTrue(%HasSmiElements(cow));
    const o = { cow: true };
    assertEquals(4, fn(cow, o));
    assertOpt();
    assertTrue(%HasObjectElements(cow));
    assertSame(o, cow[3]);

    // Fresh literal must still be untouched [1, 2, 3] with Smi elements.
    const cow2 = makeCow();
    assertTrue(%HasSmiElements(cow2));
    assertEquals([1, 2, 3], cow2);
  }
);

// 7. Three-way polymorphic feedback {PACKED_SMI, PACKED_ELEMENTS, PACKED_DOUBLE}.
testBothTiers(
  () => function pushThreeKinds(arr, x) {
    return arr.push(x);
  },
  (fn) => {
    fn([{}], 1);
    fn([1.5], 2.5);
    fn([1], 2);
  },
  (fn, assertOpt) => {
    const s = [10];
    assertTrue(%HasSmiElements(s));
    const o = { three: 3 };
    assertEquals(2, fn(s, o));
    assertOpt();
    assertTrue(%HasObjectElements(s));
    assertSame(o, s[1]);

    const d = [1.5];
    assertTrue(%HasDoubleElements(d));
    assertEquals(2, fn(d, 3.5));
    assertOpt();
    assertTrue(%HasDoubleElements(d));
    assertEquals(3.5, d[1]);
  }
);

// 8. Aliasing soundness: transitioning `a` must invalidate cached Smi map of
//    an aliased reference `b`.
testBothTiers(
  () => function pushAliased(a, b, x) {
    const first = b[0];
    a.push(x);
    return [first, b[1]];
  },
  (fn) => {
    const objArr = [{ v: 0 }];
    fn(objArr, objArr, { v: 1 });
    const smiArr = [1];
    fn(smiArr, smiArr, 2);
  },
  (fn, assertOpt) => {
    const aliased = [10];
    assertTrue(%HasSmiElements(aliased));
    const o = { v: 99 };
    const res = fn(aliased, aliased, o);
    assertOpt();
    assertEquals(10, res[0]);
    assertSame(o, res[1]);
    assertTrue(%HasObjectElements(aliased));
  }
);

// 9. Loop-based empty-array object accumulation (the JetStream3 parser pattern).
testBothTiers(
  () => function collectTokens(n) {
    const tokens = [];
    for (let i = 0; i < n; i++) {
      tokens.push({ id: i });
    }
    return tokens;
  },
  (fn) => {
    fn(5);
  },
  (fn, assertOpt) => {
    const res = fn(5);
    assertOpt();
    assertEquals(5, res.length);
    assertEquals(4, res[4].id);
  }
);
