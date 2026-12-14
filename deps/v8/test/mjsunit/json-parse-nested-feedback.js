// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// 1. Nested FieldType::Class feedback propagation across multi-level objects
// when descriptor arrays are already kJsonFast (warmed by JSON.stringify).
(function TestNestedClassFeedbackFast() {
  const items = [];
  for (let i = 0; i < 20; i++) {
    items.push({
      id: i,
      meta: {
        cat: 'devtools.timeline',
        ts: i * 100,
        inner: {frame: 'main', line: i + 1, active: true},
      },
    });
  }
  const parsed = JSON.parse(JSON.stringify(items));
  assertEquals(20, parsed.length);
  for (let i = 1; i < parsed.length; i++) {
    assertTrue(%HaveSameMap(parsed[0], parsed[i]));
    assertTrue(%HaveSameMap(parsed[0].meta, parsed[i].meta));
    assertTrue(%HaveSameMap(parsed[0].meta.inner, parsed[i].meta.inner));
    assertEquals(i + 1, parsed[i].meta.inner.line);
  }
})();

// 2. Nested feedback starting from FastIterableState::kUnknown using a raw JSON
// string with fresh keys (never constructed as JS literals or stringified
// beforehand). Element 1 exercises ParseUnknownJsonObjectProperties (both
// TryGetFieldTypeFeedback and fast_keys_matched) and promotes the descriptor
// arrays to kJsonFast for subsequent elements.
(function TestNestedClassFeedbackFromUnknown() {
  const parts = [];
  for (let i = 0; i < 10; i++) {
    parts.push(
        `{"freshId":${i},"freshMeta":{"freshCat":"ev","freshTs":${i * 10},` +
        `"freshInner":{"freshFrame":"f","freshLine":${i + 1},"freshOk":true}}}`);
  }
  const parsed = JSON.parse(`[${parts.join(',')}]`);
  assertEquals(10, parsed.length);
  for (let i = 1; i < parsed.length; i++) {
    assertTrue(%HaveSameMap(parsed[0], parsed[i]));
    assertTrue(%HaveSameMap(parsed[0].freshMeta, parsed[i].freshMeta));
    assertTrue(%HaveSameMap(
        parsed[0].freshMeta.freshInner, parsed[i].freshMeta.freshInner));
    assertEquals(i + 1, parsed[i].freshMeta.freshInner.freshLine);
    assertEquals(true, parsed[i].freshMeta.freshInner.freshOk);
  }
})();

// 3. Nested representation transitions (Smi -> Double -> HeapObject) and key
// mismatches (subsets, supersets, reordered/different keys) on raw JSON.
(function TestNestedRepresentationAndKeyMismatches() {
  const rep = JSON.parse(
      '[{"repBox":{"repVal":1,"repTag":"a"}},' +
      '{"repBox":{"repVal":2,"repTag":"b"}},' +
      '{"repBox":{"repVal":3.5,"repTag":"c"}},' +
      '{"repBox":{"repVal":4.5,"repTag":"d"}},' +
      '{"repBox":{"repVal":"str","repTag":"e"}},' +
      '{"repBox":{"repVal":null,"repTag":"f"}}]');
  assertEquals(1, rep[0].repBox.repVal);
  assertEquals(3.5, rep[2].repBox.repVal);
  assertEquals('str', rep[4].repBox.repVal);
  assertEquals(null, rep[5].repBox.repVal);
  assertTrue(%HaveSameMap(rep[4].repBox, rep[5].repBox));

  const shapes = JSON.parse(
      '[{"shBox":{"shA":1,"shB":2,"shC":3}},' +
      '{"shBox":{"shA":4,"shB":5,"shC":6}},' +
      '{"shBox":{"shA":7,"shB":8}},' +
      '{"shBox":{"shA":9,"shB":10,"shC":11,"shD":12}},' +
      '{"shBox":{"shB":13,"shA":14,"shC":15}},' +
      '{"shBox":{"shA":16,"shX":17}}]');
  assertEquals({shA: 1, shB: 2, shC: 3}, shapes[0].shBox);
  assertEquals({shA: 4, shB: 5, shC: 6}, shapes[1].shBox);
  assertTrue(%HaveSameMap(shapes[0].shBox, shapes[1].shBox));
  assertEquals({shA: 7, shB: 8}, shapes[2].shBox);
  assertEquals({shA: 9, shB: 10, shC: 11, shD: 12}, shapes[3].shBox);
  assertEquals({shB: 13, shA: 14, shC: 15}, shapes[4].shBox);
  assertEquals({shA: 16, shX: 17}, shapes[5].shBox);
})();

// 4. Pre-existing non-plain FieldType::Class maps on shared object-literal maps
// must be generalized on element 0 and never leak into JSON.parse results.
// Uses raw JSON strings (not JSON.stringify of JS object literals) so JS
// doesn't generalize the holder maps before JSON.parse runs.
(function TestGeneralizePreExistingNonPlainFieldTypeMaps() {
  class Sub {
    constructor(x, y) {
      this.x = x;
      this.y = y;
    }
  }
  const holderSub = {tag: 'sub', sub: new Sub(1, 2)};
  assertEquals(Sub.prototype, Object.getPrototypeOf(holderSub.sub));

  const customProto = {inherited: 42};
  const protoChild = Object.create(customProto);
  protoChild.x = 1;
  protoChild.y = 2;
  const holderProto = {tagProto: 'p', sub: protoChild};
  assertEquals(customProto, Object.getPrototypeOf(holderProto.sub));

  const frozenChild = Object.freeze({x: 1, y: 2});
  const holderFrozen = {tagFrozen: 'f', sub: frozenChild};
  assertTrue(Object.isFrozen(holderFrozen.sub));

  const sealedChild = Object.seal({x: 1, y: 2});
  const holderSealed = {tagSealed: 's', sub: sealedChild};
  assertTrue(Object.isSealed(holderSealed.sub));

  const nonExtChild = Object.preventExtensions({x: 1, y: 2});
  const holderNonExt = {tagNonExt: 'ne', sub: nonExtChild};
  assertFalse(Object.isExtensible(holderNonExt.sub));

  const roChild = {x: 1};
  Object.defineProperty(roChild, 'y', {
    value: 2,
    writable: false,
    enumerable: true,
    configurable: false,
  });
  JSON.stringify(roChild);
  const holderRo = {tagRo: 'ro', sub: roChild};

  const oooChild = {a: 1, b: 2, c: 3, d: 4};
  oooChild.e = 5;
  JSON.stringify(oooChild);
  const holderOoo = {tagOoo: 'ooo', sub: oooChild};

  const asProto = {x: 10, y: 20};
  const derivedFromAsProto = Object.create(asProto);
  assertEquals(10, derivedFromAsProto.x);
  const holderProtoMap = {tagProtoMap: 'pm', sub: asProto};
  assertEquals(10, holderProtoMap.sub.x);

  const realm = Realm.createAllowCrossRealmAccess();
  const crossRealmSub = Realm.eval(realm, '({x: 1, y: 2})');
  const holderRealm = {tagRealm: 'r', sub: crossRealmSub};
  assertFalse(Object.getPrototypeOf(holderRealm.sub) === Object.prototype);

  function PlainProtoCtor(x, y) {
    this.x = x;
    this.y = y;
  }
  PlainProtoCtor.prototype = Object.prototype;
  let ctorChild;
  for (let i = 0; i < 10; i++) ctorChild = new PlainProtoCtor(1, 2);
  const holderCtor = {tagCtor: 'c', sub: ctorChild};
  assertEquals(Object.prototype, Object.getPrototypeOf(holderCtor.sub));

  const accessorChild = {
    x: 1,
    get y() {
      return 2;
    },
  };
  const holderAccessor = {tagAcc: 'a', sub: accessorChild};
  assertEquals(2, holderAccessor.sub.y);

  const dictElemsChild = {x: 1, y: 2};
  dictElemsChild[100000] = 1;
  const holderDictElems = {tagDict: 'd', sub: dictElemsChild};
  assertEquals(1, holderDictElems.sub[100000]);

  const symChild = {};
  symChild.a = 1;
  symChild.b = 2;
  symChild.c = 3;
  symChild[Symbol()] = 4;
  const holderSym = {tagSym: 'sym', sub: symChild};
  assertEquals(1, holderSym.sub.a);

  const rawJson = '[' +
      '{"tag":"a","sub":{"x":1,"y":2}},' +
      '{"tag":"b","sub":{"x":3,"y":4}},' +
      '{"tagProto":"a","sub":{"x":1,"y":2}},' +
      '{"tagProto":"b","sub":{"x":3,"y":4}},' +
      '{"tagFrozen":"a","sub":{"x":1,"y":2}},' +
      '{"tagFrozen":"b","sub":{"x":3,"y":4}},' +
      '{"tagSealed":"a","sub":{"x":1,"y":2}},' +
      '{"tagSealed":"b","sub":{"x":3,"y":4}},' +
      '{"tagNonExt":"a","sub":{"x":1,"y":2}},' +
      '{"tagNonExt":"b","sub":{"x":3,"y":4}},' +
      '{"tagRo":"a","sub":{"x":1,"y":2}},' +
      '{"tagRo":"b","sub":{"x":3,"y":4}},' +
      '{"tagOoo":"a","sub":{"a":1,"b":2,"c":3,"d":4,"e":5}},' +
      '{"tagOoo":"b","sub":{"a":6,"b":7,"c":8,"d":9,"e":10}},' +
      '{"tagProtoMap":"a","sub":{"x":1,"y":2}},' +
      '{"tagProtoMap":"b","sub":{"x":3,"y":4}},' +
      '{"tagRealm":"a","sub":{"x":1,"y":2}},' +
      '{"tagRealm":"b","sub":{"x":3,"y":4}},' +
      '{"tagCtor":"a","sub":{"x":1,"y":2}},' +
      '{"tagCtor":"b","sub":{"x":3,"y":4}},' +
      '{"tagAcc":"a","sub":{"x":1,"y":2}},' +
      '{"tagAcc":"b","sub":{"x":3,"y":4}},' +
      '{"tagDict":"a","sub":{"x":1,"y":2}},' +
      '{"tagDict":"b","sub":{"x":3,"y":4}},' +
      '{"tagSym":"a","sub":{"a":1,"b":2,"c":3,"d":4}},' +
      '{"tagSym":"b","sub":{"a":5,"b":6,"c":7,"d":8}}' +
      ']';

  const res = JSON.parse(rawJson);
  for (const entry of res) {
    assertEquals(Object.prototype, Object.getPrototypeOf(entry));
    assertEquals(Object.prototype, Object.getPrototypeOf(entry.sub));
    assertFalse(entry.sub instanceof Sub);
    assertFalse(%HaveSameMap(holderCtor.sub, entry.sub));
    assertFalse(%HaveSameMap(holderAccessor.sub, entry.sub));
    assertFalse(%HaveSameMap(holderDictElems.sub, entry.sub));
    assertFalse(%HaveSameMap(holderSym.sub, entry.sub));
    assertTrue(Object.isExtensible(entry.sub));
    assertFalse(Object.isFrozen(entry.sub));
    assertFalse(Object.isSealed(entry.sub));
    assertEquals(0, Object.getOwnPropertySymbols(entry.sub).length);
    for (const key of Object.keys(entry.sub)) {
      const desc = Object.getOwnPropertyDescriptor(entry.sub, key);
      assertTrue(desc.writable);
      assertTrue(desc.enumerable);
      assertTrue(desc.configurable);
    }
    entry.sub.extra = 99;
    assertEquals(99, entry.sub.extra);
  }
})();

// 5. Nested feedback rejection for invalid maps produced by JSON.parse itself
// (the cases that actually reach IsValidJsonFeedbackMap): arrays, empty /
// index-only objects, dictionary-mode objects, deprecated maps, sparse
// dictionary elements, duplicate keys, and detached maps. Each case uses a
// distinct outer key so its FieldType::Class is fresh rather than already
// generalized to Any.
(function TestRejectJsonProducedInvalidFeedbackMaps() {
  // JSArray child followed by an object child.
  const arrToObj = JSON.parse('[{"arrSub":[1,2]},{"arrSub":{"x":1}}]');
  assertEquals([1, 2], arrToObj[0].arrSub);
  assertEquals({x: 1}, arrToObj[1].arrSub);

  // Empty object ({}) and index-only object (map_cache[0], nof == 0).
  const emptyToObj = JSON.parse('[{"emptySub":{}},{"emptySub":{"x":1}}]');
  assertEquals({}, emptyToObj[0].emptySub);
  assertEquals({x: 1}, emptyToObj[1].emptySub);

  const indexOnlyToObj = JSON.parse('[{"idxSub":{"0":1}},{"idxSub":{"x":1}}]');
  assertEquals(1, indexOnlyToObj[0].idxSub[0]);
  assertEquals({x: 1}, indexOnlyToObj[1].idxSub);

  // Dictionary-mode child (>= kMapCacheSize properties).
  const bigProps = [];
  for (let i = 0; i < 300; i++) bigProps.push(`"k${i}":${i}`);
  const bigJson = `{${bigProps.join(',')}}`;
  const dictToObj = JSON.parse(
      `[{"dictSub":${bigJson}},{"dictSub":{"x":1}},{"dictSub":${bigJson}}]`);
  assertEquals(299, dictToObj[0].dictSub.k299);
  assertEquals({x: 1}, dictToObj[1].dictSub);
  assertEquals(299, dictToObj[2].dictSub.k299);

  // Deprecated child map (on kUnknown -> kJsonFast transition): element 1's
  // second property deprecates the child map cached on `depUnkSub`, so element
  // 2 reads a deprecated map from `depUnkSub`.
  const depUnk = JSON.parse(
      '[{"depUnkSub":{"depUnkX":1},"depUnkB":null},' +
      '{"depUnkSub":{"depUnkX":2},"depUnkB":{"depUnkX":1.5}},' +
      '{"depUnkSub":{"depUnkX":3},"depUnkB":null}]');
  assertEquals(1.5, depUnk[1].depUnkB.depUnkX);
  assertEquals(3, depUnk[2].depUnkSub.depUnkX);

  // Deprecated child map on the fast path: element 0 installs Class(M_dep_smi)
  // on both fields, element 1 marks the outer descriptor array kJsonFast, and
  // element 2's `depTrigger` deprecates M_dep_smi before `depSub` reads it.
  const depFast = JSON.parse(
      '[{"depTrigger":{"dep":1},"depSub":{"dep":1}},' +
      '{"depTrigger":{"dep":1},"depSub":{"dep":1}},' +
      '{"depTrigger":{"dep":1.5},"depSub":{"dep":2}}]');
  assertEquals(1.5, depFast[2].depTrigger.dep);
  assertEquals(2, depFast[2].depSub.dep);

  // Sparse dictionary-elements child followed by a plain child.
  const sparse =
      JSON.parse('[{"sparseSub":{"100000":1,"x":1}},{"sparseSub":{"x":2}}]');
  assertEquals(1, sparse[0].sparseSub[100000]);
  assertEquals(2, sparse[1].sparseSub.x);

  // Duplicate keys (inobject > nof, unused > 0).
  const dup =
      JSON.parse('[{"dupSub":{"dupKey":1,"dupKey":2}},{"dupSub":{"dupKey":3}}]');
  assertEquals(2, dup[0].dupSub.dupKey);
  assertEquals(3, dup[1].dupSub.dupKey);

  // Detached map after exceeding kMaxNumberOfTransitions on a parent map.
  const transitions = [];
  for (let i = 0; i < 1025; i++) {
    transitions.push(`{"detBase":1,"p${i}":2}`);
  }
  JSON.parse(`[${transitions.join(',')}]`);
  const det = JSON.parse(
      '[{"detSub":{"detBase":1,"detOverflow":2}},' +
      '{"detSub":{"detBase":1,"detOverflow":3}},' +
      '{"detSub":{"detBase":1,"detOther":4}}]');
  assertEquals(2, det[0].detSub.detOverflow);
  assertEquals(3, det[1].detSub.detOverflow);
  assertEquals(4, det[2].detSub.detOther);
})();
