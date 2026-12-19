// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --expose-gc --allow-natives-syntax

// Helper to create N distinct fast maps inheriting from `proto`.
function makeInstances(proto, count) {
  const arr = [];
  for (let i = 0; i < count; i++) {
    const obj = Object.create(proto);
    obj['uniq_' + i] = i;
    arr.push(obj);
  }
  return arr;
}

// 1. Megamorphic kNonExistent + kConstantFromPrototype (Smi, old-space string,
//    old-space object/function) and fast-prototype kConst -> kMutable overwrite
//    (same type, no map change!).
(function testFastProtoConstAndNonExistent() {
  const oldObj1 = {tag: 'v1'};
  const oldObj2 = {tag: 'v2'};
  const oldFn1 = function fn1() { return 101; };
  const oldFn2 = function fn2() { return 202; };
  // Promote constants to old space before warming the megamorphic StubCache.
  gc();

  const proto = {
    smiConst: 42,
    strConst: 'hello_proto',
    objConst: oldObj1,
    fnConst: oldFn1,
  };
  const instances = makeInstances(proto, 8);

  function loadSmi(o) { return o.smiConst; }
  function loadStr(o) { return o.strConst; }
  function loadObj(o) { return o.objConst; }
  function loadFn(o) { return o.fnConst; }
  function loadMissing(o) { return o.nonExistentProp; }
  function keyedLoad(o, k) { return o[k]; }

  %PrepareFunctionForOptimization(loadObj);
  %PrepareFunctionForOptimization(loadFn);
  %PrepareFunctionForOptimization(loadMissing);
  %PrepareFunctionForOptimization(loadStr);

  // Warm into megamorphic state (>4 maps) so StubCache inline entries are used.
  for (let iter = 0; iter < 2; iter++) {
    for (const o of instances) {
      assertEquals(42, loadSmi(o));
      assertEquals('hello_proto', loadStr(o));
      assertSame(oldObj1, loadObj(o));
      assertSame(oldFn1, loadFn(o));
      assertEquals(undefined, loadMissing(o));
      assertSame(oldObj1, keyedLoad(o, 'objConst'));
      assertEquals(undefined, keyedLoad(o, 'nonExistentProp'));
    }
  }

  // Optimize megamorphic helpers to deterministically cover
  // GenerateLoadIC_Megamorphic (both valid inline hits and post-invalidation
  // misses below).
  %OptimizeFunctionOnNextCall(loadObj);
  %OptimizeFunctionOnNextCall(loadFn);
  %OptimizeFunctionOnNextCall(loadMissing);
  %OptimizeFunctionOnNextCall(loadStr);
  for (const o of instances) {
    assertSame(oldObj1, loadObj(o));
    assertSame(oldFn1, loadFn(o));
    assertEquals(undefined, loadMissing(o));
    assertEquals('hello_proto', loadStr(o));
  }

  // Overwrite kConst data property on fast prototype with same-type old-space
  // object (kConst -> kMutable transition, no map change!).
  proto.objConst = oldObj2;
  proto.fnConst = oldFn2;
  proto.smiConst = 99;
  for (const o of instances) {
    assertSame(oldObj2, loadObj(o));
    assertSame(oldFn2, loadFn(o));
    assertEquals(99, loadSmi(o));
    assertSame(oldObj2, keyedLoad(o, 'objConst'));
  }

  // Define previously non-existent property on prototype.
  proto.nonExistentProp = 'now_exists';
  for (const o of instances) {
    assertEquals('now_exists', loadMissing(o));
    assertEquals('now_exists', keyedLoad(o, 'nonExistentProp'));
  }

  // Delete constant property on prototype -> becomes undefined.
  delete proto.strConst;
  for (const o of instances) {
    assertEquals(undefined, loadStr(o));
  }
})();

// 2. Object.defineProperty: reconfigure value and convert data -> accessor.
(function testDefinePropertyAndAccessorTransition() {
  const val1 = {id: 1};
  const val2 = {id: 2};
  gc();

  const proto = {x: val1, y: 7};
  const instances = makeInstances(proto, 8);
  function getX(o) { return o.x; }
  function getY(o) { return o.y; }

  for (let i = 0; i < 10; i++) {
    for (const o of instances) {
      assertSame(val1, getX(o));
      assertEquals(7, getY(o));
    }
  }

  Object.defineProperty(proto, 'x', {value: val2});
  for (const o of instances) {
    assertSame(val2, getX(o));
  }

  // Reconfigure data property into an accessor getter using `this`.
  Object.defineProperty(proto, 'y', {
    get() { return this.uniq_0 !== undefined ? 1000 : 2000; },
    configurable: true,
  });
  assertEquals(1000, getY(instances[0]));
  for (let i = 1; i < instances.length; i++) {
    assertEquals(2000, getY(instances[i]));
  }
})();

// 3. Multi-level prototype chain: grandparent mutation, intermediate shadowing,
//    and Object.setPrototypeOf on intermediate prototype.
(function testGrandparentAndSetPrototypeOf() {
  const gpVal1 = {level: 'gp1'};
  const gpVal2 = {level: 'gp2'};
  const altVal = {level: 'alt'};
  gc();

  const grandProto = {gp: gpVal1};
  const midProto = Object.create(grandProto);
  const instances = makeInstances(midProto, 8);

  function getGp(o) { return o.gp; }
  function getAbsent(o) { return o.absentOnChain; }

  for (let i = 0; i < 10; i++) {
    for (const o of instances) {
      assertSame(gpVal1, getGp(o));
      assertEquals(undefined, getAbsent(o));
    }
  }

  // Mutate grandparent property.
  grandProto.gp = gpVal2;
  for (const o of instances) {
    assertSame(gpVal2, getGp(o));
  }

  // Add property on grandparent -> invalidates inline kNonExistent.
  grandProto.absentOnChain = 1234;
  for (const o of instances) {
    assertEquals(1234, getAbsent(o));
  }

  // Shadow on intermediate prototype.
  midProto.gp = altVal;
  for (const o of instances) {
    assertSame(altVal, getGp(o));
  }

  // Re-warm and swap intermediate prototype's prototype via setPrototypeOf.
  delete midProto.gp;
  for (let i = 0; i < 5; i++) {
    for (const o of instances) {
      assertSame(gpVal2, getGp(o));
    }
  }
  const newGrandProto = {gp: 'from_new_gp'};
  gc();
  Object.setPrototypeOf(midProto, newGrandProto);
  for (const o of instances) {
    assertEquals('from_new_gp', getGp(o));
  }
})();

// 4. Dictionary-mode prototype mutations (overwrite, add, delete).
(function testDictionaryModePrototype() {
  const v1 = {d: 1};
  const v2 = {d: 2};
  gc();

  const dictProto = {a: v1, tmp1: 1, tmp2: 2};
  delete dictProto.tmp1;  // Force dictionary mode.
  const instances = makeInstances(dictProto, 8);

  function getA(o) { return o.a; }
  function getMissing(o) { return o.dictMissing; }

  for (let i = 0; i < 10; i++) {
    for (const o of instances) {
      assertSame(v1, getA(o));
      assertEquals(undefined, getMissing(o));
    }
  }

  dictProto.a = v2;
  for (const o of instances) {
    assertSame(v2, getA(o));
  }

  dictProto.dictMissing = 'added_to_dict';
  for (const o of instances) {
    assertEquals('added_to_dict', getMissing(o));
  }

  delete dictProto.a;
  for (const o of instances) {
    assertEquals(undefined, getA(o));
  }
})();

// 5. Proxy inserted into prototype chain via Object.setPrototypeOf.
(function testProxyOnPrototypeChain() {
  const proto = {p: 11};
  const instances = makeInstances(proto, 8);
  function getP(o) { return o.p; }
  function getQ(o) { return o.q; }

  for (let i = 0; i < 10; i++) {
    for (const o of instances) {
      assertEquals(11, getP(o));
      assertEquals(undefined, getQ(o));
    }
  }

  let trapCalls = 0;
  const proxyProto = new Proxy({}, {
    get(target, prop) {
      trapCalls++;
      return 'proxied_' + String(prop);
    }
  });
  Object.setPrototypeOf(proto, proxyProto);

  for (const o of instances) {
    assertEquals('proxied_q', getQ(o));
  }
  assertEquals(instances.length, trapCalls);
})();

// 6. GC safety: young-generation vs old-generation constant values across
//    minor GC and major GC.
(function testGCYoungAndOldConstants() {
  const oldVal = {gen: 'old'};
  gc();  // Promote oldVal.

  // Allocate youngVal in new space right before warming the IC.
  const youngVal = {gen: 'young', payload: 123};
  const proto = {oldProp: oldVal, youngProp: youngVal};
  const instances = makeInstances(proto, 8);

  function getOld(o) { return o.oldProp; }
  function getYoung(o) { return o.youngProp; }
  function getNone(o) { return o.gcNone; }

  for (let i = 0; i < 10; i++) {
    for (const o of instances) {
      assertSame(oldVal, getOld(o));
      assertSame(youngVal, getYoung(o));
      assertEquals(undefined, getNone(o));
    }
  }

  // Trigger Minor GC: StubCache survives Minor GC, so old inline entries
  // remain valid and young constants (not inlined) must remain intact.
  gc({type: 'minor'});
  for (const o of instances) {
    assertSame(oldVal, getOld(o));
    assertEquals('young', getYoung(o).gen);
    assertEquals(123, getYoung(o).payload);
    assertEquals(undefined, getNone(o));
  }

  // Trigger Major GC: clears StubCache, then repopulate (now youngVal is old).
  gc();
  for (let i = 0; i < 5; i++) {
    for (const o of instances) {
      assertSame(oldVal, getOld(o));
      assertSame(youngVal, getYoung(o));
      assertEquals(undefined, getNone(o));
    }
  }

  // Mutate after Major GC repopulation to confirm validity cell still
  // invalidates.
  proto.youngProp = 'replaced_after_gc';
  proto.gcNone = 777;
  for (const o of instances) {
    assertEquals('replaced_after_gc', getYoung(o));
    assertEquals(777, getNone(o));
  }
})();

// 7. CopyICToMegamorphicCache with stale polymorphic validity cell:
//    Ensure transitioning polymorphic -> megamorphic does NOT install a stale
//    polymorphic handler (both old-space HeapObject kConstantFromPrototype and
//    kNonExistent).
(function testStalePolymorphicToMegamorphic() {
  const valA1 = {tag: 'A1'};
  const valA2 = {tag: 'A2'};
  const valB = {tag: 'B'};
  const addedVal = {tag: 'added'};
  // Promote values to old space so kConstantFromPrototype is eligible for
  // StubCache inlining.
  gc();

  const pA = {k: valA1};
  const pB = {k: valB};
  const a1 = Object.create(pA); a1.a = 1;
  const b1 = Object.create(pB); b1.b = 1;
  const b2 = Object.create(pB); b2.c = 1;
  const b3 = Object.create(pB); b3.d = 1;
  const b4 = Object.create(pB); b4.e = 1;
  const b5 = Object.create(pB); b5.f = 1;

  function loadK(o) { return o.k; }
  function loadMissingK(o) { return o.missingK; }

  // Warm polymorphic ICs with a1 (pA) and b1 (pB).
  for (let i = 0; i < 5; i++) {
    assertSame(valA1, loadK(a1));
    assertSame(valB, loadK(b1));
    assertEquals(undefined, loadMissingK(a1));
    assertEquals(undefined, loadMissingK(b1));
  }

  // Invalidate pA while loadK/loadMissingK are still polymorphic (a1's
  // handlers in the feedback vector now have an invalidated validity cell).
  pA.k = valA2;
  pA.missingK = addedVal;

  // Push loadK/loadMissingK to megamorphic using b2..b5 WITHOUT touching a1
  // first! CopyICToMegamorphicCache copies (a1's map, stale handler) during
  // transition.
  for (const o of [b2, b3, b4, b5]) {
    assertSame(valB, loadK(o));
    assertEquals(undefined, loadMissingK(o));
  }

  // Now load from a1: must observe valA2/addedVal, NOT stale valA1/undefined!
  assertSame(valA2, loadK(a1));
  assertSame(addedVal, loadMissingK(a1));
})();

// 8. Megamorphic super property loads (`LoadSuperIC`) + mutation.
(function testMegamorphicSuperLoad() {
  const grandVal = {superTag: 1};
  gc();
  const grand = {sprop: grandVal};

  function makeSubClass(i) {
    const mid = Object.create(grand);
    mid['mid_' + i] = i;
    class C {
      getS() { return super.sprop; }
      getSMissing() { return super.sMissing; }
    }
    Object.setPrototypeOf(C.prototype, mid);
    return new C();
  }

  const objs = [];
  for (let i = 0; i < 8; i++) objs.push(makeSubClass(i));

  function callSuper(o) { return o.getS(); }
  function callSuperMissing(o) { return o.getSMissing(); }

  for (let iter = 0; iter < 5; iter++) {
    for (const o of objs) {
      assertSame(grandVal, callSuper(o));
      assertEquals(undefined, callSuperMissing(o));
    }
  }

  grand.sprop = 555;
  grand.sMissing = 'super_added';
  for (const o of objs) {
    assertEquals(555, callSuper(o));
    assertEquals('super_added', callSuperMissing(o));
  }
})();

// 9. StoreIC + LoadIC megamorphic interaction on the same keys & maps.
(function testStoreLoadMegamorphicInteraction() {
  const sharedVal1 = {v: 10};
  const sharedVal2 = {v: 20};
  // Promote to old space so loadShared installs inline StubCache entries.
  gc();

  const proto = {shared: sharedVal1};
  const instances = makeInstances(proto, 8);

  function loadShared(o) { return o.shared; }
  function storeShared(o, v) { o.shared = v; }

  for (let i = 0; i < 10; i++) {
    for (const o of instances) {
      assertSame(sharedVal1, loadShared(o));
    }
  }

  // Storing to own property transitions each instance's map; loading must now
  // return the own property value while untouched instances still read proto.
  const fresh = makeInstances(proto, 8);
  for (let i = 0; i < instances.length; i++) {
    storeShared(instances[i], 100 + i);
  }
  for (let i = 0; i < instances.length; i++) {
    assertEquals(100 + i, loadShared(instances[i]));
    assertSame(sharedVal1, loadShared(fresh[i]));
  }

  // Mutating proto still updates fresh instances, not shadowed instances.
  proto.shared = sharedVal2;
  for (let i = 0; i < instances.length; i++) {
    assertEquals(100 + i, loadShared(instances[i]));
    assertSame(sharedVal2, loadShared(fresh[i]));
  }
})();

// 10. Unrelated prototype mutations must not invalidate inline entries for
//     independent prototype chains.
(function testUnrelatedPrototypeIsolation() {
  const valA = {tag: 'A'};
  const valB1 = {tag: 'B1'};
  const valB2 = {tag: 'B2'};
  gc();

  const protoA = {prop: valA};
  const protoB = {prop: valB1};
  const instancesA = makeInstances(protoA, 8);
  const instancesB = makeInstances(protoB, 8);

  function loadProp(o) { return o.prop; }
  function loadAbsent(o) { return o.absentProp; }

  for (let i = 0; i < 10; i++) {
    for (const o of instancesA) {
      assertSame(valA, loadProp(o));
      assertEquals(undefined, loadAbsent(o));
    }
    for (const o of instancesB) {
      assertSame(valB1, loadProp(o));
      assertEquals(undefined, loadAbsent(o));
    }
  }

  // Repeatedly mutate protoB; instancesA must keep returning valA/undefined
  // while instancesB observe the updated values.
  protoB.prop = valB2;
  protoB.absentProp = 42;
  for (const o of instancesA) {
    assertSame(valA, loadProp(o));
    assertEquals(undefined, loadAbsent(o));
  }
  for (const o of instancesB) {
    assertSame(valB2, loadProp(o));
    assertEquals(42, loadAbsent(o));
  }
})();
