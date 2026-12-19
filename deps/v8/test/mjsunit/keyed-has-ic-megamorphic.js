// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --expose-gc

// Megamorphic `in` memoizes prototype chain walks in PrototypeHasCache, keyed
// by the receiver prototype's validity cell and the property name. Lookups
// must never return stale results, create validity cells, or convert
// dictionary-mode prototypes to fast mode.

// Create enough distinct shapes to push every `in` site into MEGAMORPHIC.
const objs = Array.from({length: 8}, (_, i) => ({['f' + i]: i, common: 1}));

function drive(fn) {
  %PrepareFunctionForOptimization(fn);
  for (const o of objs) fn(o);
  return fn;
}

function megamorphic(fn) {
  const feedback = %GetFeedback(drive(fn));
  // Feedback-to-string is only available in OBJECT_PRINT builds.
  if (feedback !== undefined) {
    const slot = feedback.find(entry => entry[0] === 'HasKeyed');
    assertEquals('MEGAMORPHIC', slot[1], fn.name);
  }
  return fn;
}

// The megamorphic path only memoizes chains with an existing validity cell.
// Triggering a missing named load creates one because its LoadNonExistent
// handler depends on the entire prototype chain.
function ensureValidityCell(o) {
  const load = new Function('o', 'return o.__no_such_property__;');
  %PrepareFunctionForOptimization(load);
  load(o);
  load(o);
}

// Call twice so the first lookup populates the cache and the second hits it.
function check(expected, fn, o) {
  assertEquals(expected, fn(o));
  assertEquals(expected, fn(o));
}

const hasTarget = megamorphic(function hasTarget(o) { return 'target' in o; });
const hasCommon = megamorphic(function hasCommon(o) { return 'common' in o; });
const hasProto = megamorphic(function hasProto(o) { return 'protoProp' in o; });
let key = 'target';
const hasKey = megamorphic(function hasKey(o) { return key in o; });

let trapCalls = 0;
let trapAnswer = false;
const proxy = new Proxy({}, {has: () => (trapCalls++, trapAnswer)});

(function TestMemoIsSharedAndCleared() {
  // Receivers of different shapes with the same prototype share entries.
  const proto = {inherited: 1};
  const a = Object.create(proto);
  a.x = 1;
  const b = Object.create(proto);
  b.y = 1;
  assertNotEquals(true, %HaveSameMap(a, b));
  const hasInherited =
      megamorphic(function hasInherited(o) { return 'inherited' in o; });
  // Without a validity cell, the chain is just walked.
  check(true, hasInherited, Object.create({inherited: 1}));
  ensureValidityCell(a);
  check(true, hasInherited, a);
  check(false, hasTarget, a);
  check(true, hasInherited, b);
  check(false, hasTarget, b);
  check(true, hasCommon, objs[0]);
  %ClearMegamorphicStubCache();
  check(true, hasInherited, b);
  gc();
  check(false, hasTarget, a);
})();

(function TestDeadCellsAndNamesAreNotConfused() {
  // Entries do not keep their cell and name alive. A full GC clears the table
  // before a new object can reuse the address of a dead one.
  for (let round = 0; round < 3; round++) {
    for (let i = 0; i < 100; i++) {
      const expected = ((i + round) & 1) === 1;
      const sym = Symbol();
      const o = Object.create(expected ? {target: 1, [sym]: 1} : {other: 1});
      ensureValidityCell(o);
      key = 'target';
      check(expected, hasKey, o);
      key = sym;
      check(expected, hasKey, o);
    }
    gc();
  }
})();

// Anything that changes the outcome of the walk invalidates the cell.
(function TestPrototypeMutation() {
  const top = {};
  const middle = Object.create(top);
  middle.m = 1;
  const bottom = Object.create(middle);
  bottom.b = 1;
  const o = Object.create(bottom);
  for (const holder of [bottom, top, Object.prototype]) {
    ensureValidityCell(o);
    check(false, hasProto, o);
    holder.protoProp = 1;
    check(true, hasProto, o);
    ensureValidityCell(o);
    check(true, hasProto, o);
    delete holder.protoProp;
    check(false, hasProto, o);
  }
})();

(function TestDictionaryPrototypeMutation() {
  // A dictionary-mode prototype keeps its map across property changes, so
  // only its validity cell updates. Adding more than kMaxNumberOfDescriptors
  // properties prevents the load helper from turning it fast.
  function Sub() {}
  const proto = Sub.prototype = Object.create({});
  for (let i = 0; i < 1050; i++) proto['m' + i] = i;
  const o = new Sub();
  ensureValidityCell(o);
  assertNotEquals(true, %HasFastProperties(proto));
  check(false, hasProto, o);
  proto.protoProp = 1;
  check(true, hasProto, o);
  ensureValidityCell(o);
  check(true, hasProto, o);
  delete proto.protoProp;
  check(false, hasProto, o);
  ensureValidityCell(o);
  check(false, hasProto, o);
  Object.defineProperty(proto, 'protoProp', {get() {}, configurable: true});
  check(true, hasProto, o);
  delete proto.protoProp;
  check(false, hasProto, o);
  assertNotEquals(true, %HasFastProperties(proto));
})();

(function TestSetPrototypeOf() {
  const top = {};
  const middle = Object.create(top);
  const o = Object.create(middle);
  let expected = false;
  for (const [proto, next] of [[{protoProp: 1}, true], [top, false],
                               [null, false]]) {
    ensureValidityCell(o);
    check(expected, hasProto, o);
    Object.setPrototypeOf(middle, proto);
    check(expected = next, hasProto, o);
  }
  const p = Object.create({protoProp: 1});
  ensureValidityCell(p);
  check(true, hasProto, p);
  Object.setPrototypeOf(p, {});
  check(false, hasProto, p);
  Object.setPrototypeOf(p, null);
  check(false, hasProto, p);
})();

(function TestProxy() {
  // Proxies must always invoke their trap and never be memoized.
  const middle = {};
  const o = Object.create(middle);
  ensureValidityCell(o);
  check(false, hasProto, o);
  Object.setPrototypeOf(middle, proxy);
  ensureValidityCell(o);
  const calls = trapCalls;
  for (const receiver of [proxy, Object.create(proxy), o]) {
    trapAnswer = true;
    check(true, hasProto, receiver);
    trapAnswer = false;
    check(false, hasProto, receiver);
  }
  assertEquals(calls + 12, trapCalls);
})();

(function TestGlobal() {
  // Global objects use property cells, which validity cells do not cover.
  const o = Object.create(globalThis);
  const leaf = Object.create(Object.create(o));
  ensureValidityCell(o);
  ensureValidityCell(leaf);
  for (const receiver of [globalThis, o, leaf]) {
    check(false, hasProto, receiver);
    globalThis.protoProp = 1;
    check(true, hasProto, receiver);
    delete globalThis.protoProp;
    check(false, hasProto, receiver);
  }
})();

(function TestTypedArray() {
  // Typed arrays treat canonical numeric strings as absent elements and stop
  // the lookup regardless of properties further up the prototype chain.
  const ta = new Uint8Array(4);
  const o = Object.create(ta);
  const plain = Object.create({});
  ensureValidityCell(o);
  ensureValidityCell(plain);
  Object.prototype['1.5'] = Object.prototype['-0'] = 1;
  Object.prototype.notNumeric = 1;
  try {
    for (const [k, inTypedArray, inPlain] of [
             ['1.5', false, true], ['-0', false, true],
             ['notNumeric', true, true], ['length', true, false]]) {
      key = k;
      check(inTypedArray, hasKey, ta);
      check(inTypedArray, hasKey, o);
      check(inPlain, hasKey, plain);
    }
  } finally {
    delete Object.prototype['1.5'];
    delete Object.prototype['-0'];
    delete Object.prototype.notNumeric;
  }
})();

(function TestPrototypeSetupModeIsLeftAlone() {
  // Regression test for b/582328714. Megamorphic `in` must not convert a
  // prototype in setup mode to fast properties, which caused quadratic setup.
  function Base() {}
  Base.prototype.base = function() {};
  function Sub() {}
  const proto = Sub.prototype = Object.create(Base.prototype);
  proto.constructor = Sub;
  const child = new Sub();
  assertNotEquals(true, %HasFastProperties(proto));
  for (let i = 0; i < 50; i++) {
    key = 'method' + i;
    assertFalse(hasKey(proto));
    proto[key] = function() {};
    check(true, hasKey, proto);
    check(false, hasTarget, child);
    check(true, hasKey, child);
  }
  key = 'base';
  check(true, hasKey, proto);
  check(true, hasKey, child);
  assertNotEquals(true, %HasFastProperties(proto));
})();

// Own properties, also of dictionary-mode receivers, are looked up inline.
objs[0].target = 42;
check(true, hasTarget, objs[0]);
delete objs[0].target;
check(false, hasTarget, objs[0]);
const dictWith = {a: 1, b: 2};
const dictWithout = {a: 1, b: 2};
delete dictWith.a;
delete dictWithout.a;
dictWith.target = 1;
assertNotEquals(true, %HasFastProperties(dictWith));
assertNotEquals(false, %HaveSameMap(dictWith, dictWithout));
ensureValidityCell(dictWithout);
check(false, hasTarget, dictWithout);
check(true, hasTarget, dictWith);
delete dictWith.target;
check(false, hasTarget, dictWith);
dictWith.target = 1;
check(true, hasTarget, dictWith);

// `in` runs no getters. Non-enumerable and inherited properties count.
let getterCalls = 0;
class WithAccessor { get target() { getterCalls++; } }
const withAccessor = new WithAccessor();
ensureValidityCell(withAccessor);
check(true, hasTarget, withAccessor);
assertEquals(0, getterCalls);
check(true, hasTarget, Object.defineProperty({}, 'target', {value: 1}));
check(true, hasTarget, Object.create({target: 1}));
check(false, hasTarget, Object.create(null));

// `f.prototype` and `wrapper.length` are special for loads.
function Fn() {}
const hasPrototype =
    megamorphic(function hasPrototype(o) { return 'prototype' in o; });
const hasLength = megamorphic(function hasLength(o) { return 'length' in o; });
check(true, hasPrototype, Fn);
check(true, hasLength, new String('abc'));

// Symbols are unique names, while private names are only checked on the
// receiver and never trigger a proxy trap.
const sym = Symbol('s');
const hasSym = megamorphic(function hasSym(o) { return sym in o; });
check(true, hasSym, {[sym]: 1});
check(false, hasSym, {});
const inheritsSym = Object.create({[sym]: 1});
ensureValidityCell(inheritsSym);
check(true, hasSym, inheritsSym);
class Branded {
  #field = 1;
  #method() {}
  static hasField(o) { return #field in o; }
  static hasBrand(o) { return #method in o; }
}
const hasField = megamorphic(Branded.hasField);
const hasBrand = drive(Branded.hasBrand);
const branded = new Branded();
const inheritsBranded = Object.create(branded);
ensureValidityCell(inheritsBranded);
const callsBefore = trapCalls;
for (const [o, expected] of [[branded, true], [inheritsBranded, false],
                             [objs[0], false], [proxy, false]]) {
  check(expected, hasField, o);
  check(expected, hasBrand, o);
}
assertEquals(callsBefore, trapCalls);

// Without a feedback vector, the has IC uses the megamorphic builtin too.
function hasCommonNoVector(o) { return 'common' in o; }
for (const o of objs) assertTrue(hasCommonNoVector(o));
assertFalse(hasCommonNoVector({}));

// Smi, index and non-internalized keys take the generic path.
const arr = [1, 2, 3];
const i32 = new Int32Array(4);
for (const [k, o, expected] of [
         [0, arr, true], [5, arr, false], [0, i32, true], [9, i32, false],
         ['length', arr, true], ['length', i32, true], ['5', {5: 1}, true],
         ['6', {5: 1}, false], ['5', [0, 1, 2, 3, 4, 5], true],
         ['comm' + String.fromCharCode(111) + 'n', objs[2], true],
         ['targ' + String.fromCharCode(101) + 't', objs[2], false]]) {
  key = k;
  check(expected, hasKey, o);
}
for (const prim of [1, 1.5, 'str', true, Symbol(), null, undefined]) {
  assertThrows(() => hasTarget(prim), TypeError);
}

(function TestRandomTransitions() {
  // Megamorphic `in` agrees with Reflect.has under random mutations.
  let seed = 42;
  const rnd = n => (seed = seed * 48271 % 2147483647) % n;
  const keys = ['p0', 'p1', 'p2', '1.5', 'length', Symbol('s')];
  const protos =
      [{}, {p0: 1}, Object.create({p1: 1}), new Uint8Array(2), proxy];
  const pool = protos.concat(
      Array.from({length: 10}, (_, i) => Object.create(protos[i % 5])));
  for (let i = 0; i < 500; i++) {
    const o = pool[rnd(pool.length)];
    const k = keys[rnd(keys.length)];
    switch (rnd(8)) {
      case 0: o[k] = i; break;
      case 1: delete o[k]; break;
      case 2:
        // Skip the proxy because its prototype belongs to its target.
        if (o !== proxy) Reflect.setPrototypeOf(o, pool[rnd(pool.length)]);
        break;
      case 3: ensureValidityCell(o); break;
      case 4: rnd(10) ? %ClearMegamorphicStubCache() : gc(); break;
      default:
        key = k;
        trapAnswer = rnd(2) === 0;
        check(Reflect.has(o, k), hasKey, o);
    }
  }
})();
