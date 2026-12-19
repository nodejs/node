// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
//
// Flags: --allow-natives-syntax --maglev-assert-types --turbolev
// Flags: --expose-externalize-string

const hasOwn = Object.prototype.hasOwnProperty;

function callHasOwn(o, k) {
  return hasOwn.call(o, k);
}

function methodHasOwn(o, k) {
  return o.hasOwnProperty(k);
}

function branchHasOwn(o, k) {
  if (!hasOwn.call(o, k)) return 0;
  return hasOwn.call(o, k) === true ? 1 : -1;
}

function shallowEqual(a, b) {
  const keys = Object.keys(a);
  for (let i = 0; i < keys.length; i++) {
    const k = keys[i];
    if (!hasOwn.call(b, k) || a[k] !== b[k]) return false;
  }
  return true;
}

// Fast objects (empty, <=4 descriptors, >4 descriptors, >32 descriptors).
const empty = {};
const small = { a: 1, b: 2 };
const medium = { a: 1, b: 2, c: 3, d: 4, e: 5, f: 6, g: 7, h: 8 };
const large = {};
for (let i = 0; i < 40; i++) large['prop_' + i] = i;

// Dictionary-mode object and null-prototype object.
const dict = {};
for (let i = 0; i < 20; i++) dict['d_' + i] = i;
for (let i = 0; i < 10; i++) delete dict['d_' + i];
const nullProto = Object.create(null);
nullProto.x = 1;

// Prototype inheritance.
const proto = { inherited: 42 };
const child = Object.create(proto);
child.own = 1;

// Symbol keys.
const symOwn = Symbol('own');
const symInherited = Symbol('inherited');
const symMissing = Symbol('missing');
proto[symInherited] = 1;
child[symOwn] = 2;

// Non-internalized & externalized string keys.
const nonInternPresent = ('prop_' + '15').slice(0);
const nonInternMissing = ('missing_str_' + '999').slice(0);
const extPresent = createExternalizableString('ext_present_key_01');
externalizeString(extPresent);
const extMissing = createExternalizableString('ext_missing_key_01');
externalizeString(extMissing);
medium.ext_present_key_01 = 99;

// Warmup and optimize.
for (const fn of [callHasOwn, methodHasOwn]) {
  %PrepareFunctionForOptimization(fn);
  assertTrue(fn(small, 'a'));
  assertFalse(fn(small, 'z'));
  assertTrue(fn(medium, 'f'));
  assertTrue(fn(large, 'prop_35'));
  assertFalse(fn(large, 'prop_99'));
  assertTrue(fn(dict, 'd_15'));
  assertFalse(fn(dict, 'd_0'));
  assertFalse(fn(empty, 'a'));
  %OptimizeFunctionOnNextCall(fn);
}
%PrepareFunctionForOptimization(branchHasOwn);
assertEquals(1, branchHasOwn(small, 'a'));
assertEquals(0, branchHasOwn(small, 'z'));
assertEquals(1, branchHasOwn(medium, 'f'));
assertEquals(0, branchHasOwn(empty, 'a'));
%OptimizeFunctionOnNextCall(branchHasOwn);

// Fast / dictionary / prototype / symbol / external string checks.
assertTrue(callHasOwn(small, 'a'));
assertFalse(callHasOwn(small, 'z'));
assertFalse(callHasOwn(empty, 'a'));
assertTrue(callHasOwn(medium, 'h'));
assertTrue(callHasOwn(large, 'prop_0'));
assertTrue(callHasOwn(large, 'prop_39'));
assertFalse(callHasOwn(large, 'prop_40'));
assertTrue(callHasOwn(dict, 'd_19'));
assertFalse(callHasOwn(dict, 'd_5'));
assertTrue(callHasOwn(nullProto, 'x'));
assertFalse(callHasOwn(nullProto, 'toString'));
assertTrue(callHasOwn(child, 'own'));
assertFalse(callHasOwn(child, 'inherited'));
assertTrue(callHasOwn(child, symOwn));
assertFalse(callHasOwn(child, symInherited));
assertFalse(callHasOwn(child, symMissing));
assertTrue(callHasOwn(large, nonInternPresent));
assertFalse(callHasOwn(large, nonInternMissing));
assertTrue(callHasOwn(medium, extPresent));
assertFalse(callHasOwn(medium, extMissing));
assertEquals(1, branchHasOwn(medium, 'a'));
assertEquals(0, branchHasOwn(medium, 'nope'));
assertEquals(1, branchHasOwn(medium, extPresent));
assertEquals(0, branchHasOwn(medium, extMissing));
assertTrue(methodHasOwn(medium, 'e'));
assertFalse(methodHasOwn(child, 'inherited'));
assertOptimized(callHasOwn);
assertOptimized(branchHasOwn);

// Elements / arrays / typed arrays / string wrappers.
const smiArr = [10, 20, 30];
const holeyArr = [1, , 3];
const dblArr = [1.5, 2.5];
const dictArr = [];
dictArr[100000] = 7;
const ta = new Uint8Array(4);
const strObj = new String('abc');

assertTrue(callHasOwn(smiArr, 0));
assertTrue(callHasOwn(smiArr, '1'));
assertFalse(callHasOwn(smiArr, 5));
assertFalse(callHasOwn(smiArr, -1));
assertTrue(callHasOwn(holeyArr, 0));
assertFalse(callHasOwn(holeyArr, 1));
assertTrue(callHasOwn(holeyArr, 2));
assertTrue(callHasOwn(dblArr, 1));
assertFalse(callHasOwn(dblArr, 2));
assertTrue(callHasOwn(dictArr, 100000));
assertFalse(callHasOwn(dictArr, 0));
assertTrue(callHasOwn(ta, 3));
assertFalse(callHasOwn(ta, 4));
assertTrue(callHasOwn(strObj, 0));
assertTrue(callHasOwn(strObj, 'length'));
assertFalse(callHasOwn(strObj, 3));

// Primitive receivers.
assertFalse(callHasOwn(42, 'a'));
assertFalse(callHasOwn(42, 0));
assertFalse(callHasOwn(42, symOwn));
assertFalse(callHasOwn(3.14, 'a'));
assertTrue(callHasOwn('abc', 0));
assertTrue(callHasOwn('abc', 'length'));
assertFalse(callHasOwn('abc', 3));
assertFalse(callHasOwn(true, 'a'));
assertFalse(callHasOwn(Symbol('s'), 'a'));
assertFalse(callHasOwn(1n, 'a'));

// Global object.
globalThis.__testHasOwnGlobalProp = 123;
assertTrue(callHasOwn(globalThis, '__testHasOwnGlobalProp'));
assertFalse(callHasOwn(globalThis, '__testHasOwnGlobalMissing'));
delete globalThis.__testHasOwnGlobalProp;

// Proxy receiver (including throwing trap).
let trapLog = [];
const proxy = new Proxy({ p: 1 }, {
  getOwnPropertyDescriptor(target, prop) {
    trapLog.push(prop);
    if (prop === 'throw') throw new RangeError('proxy-throw');
    return Reflect.getOwnPropertyDescriptor(target, prop);
  },
});
assertTrue(callHasOwn(proxy, 'p'));
assertFalse(callHasOwn(proxy, 'q'));
assertEquals(['p', 'q'], trapLog);
assertThrows(() => callHasOwn(proxy, 'throw'), RangeError);

// Side-effecting ToPropertyKey on key.
const mutObj = { a: 1 };
assertTrue(callHasOwn(mutObj, {
  toString() {
    mutObj.dynamic = 2;
    return 'dynamic';
  },
}));
assertFalse(callHasOwn(mutObj, {
  toString() {
    delete mutObj.a;
    return 'a';
  },
}));

// Null/undefined receiver: ToPropertyKey(key) runs BEFORE ToObject(this).
assertThrows(() => callHasOwn(null, 'a'), TypeError);
assertThrows(() => callHasOwn(undefined, 'a'), TypeError);
assertThrows(() => callHasOwn(null, {
  toString() { throw new RangeError('key-first'); },
}), RangeError);
assertThrows(() => callHasOwn(undefined, {
  toString() { throw new RangeError('key-first'); },
}), RangeError);

// Missing argument (key defaults to undefined -> "undefined") & extra args.
function noArgHasOwn(o) {
  return hasOwn.call(o);
}
function extraArgHasOwn(o, k) {
  return hasOwn.call(o, k, 'ignored');
}
function detachedHasOwn(k) {
  return hasOwn(k);
}
%PrepareFunctionForOptimization(noArgHasOwn);
%PrepareFunctionForOptimization(extraArgHasOwn);
%PrepareFunctionForOptimization(detachedHasOwn);
assertFalse(noArgHasOwn({ a: 1 }));
assertTrue(noArgHasOwn({ undefined: 1 }));
assertTrue(extraArgHasOwn({ a: 1 }, 'a'));
try { detachedHasOwn('a'); } catch (e) {}
%OptimizeFunctionOnNextCall(noArgHasOwn);
%OptimizeFunctionOnNextCall(extraArgHasOwn);
%OptimizeFunctionOnNextCall(detachedHasOwn);
assertFalse(noArgHasOwn({ a: 1 }));
assertTrue(noArgHasOwn({ undefined: 1 }));
assertTrue(extraArgHasOwn({ a: 1 }, 'a'));
assertFalse(extraArgHasOwn({ a: 1 }, 'ignored'));
assertThrows(() => detachedHasOwn('a'), TypeError);

// Object.hasOwn: ToObject(O) runs BEFORE ToPropertyKey(P).
function callObjectHasOwn(o, k) {
  return Object.hasOwn(o, k);
}
%PrepareFunctionForOptimization(callObjectHasOwn);
assertTrue(callObjectHasOwn(medium, 'a'));
assertFalse(callObjectHasOwn(child, 'inherited'));
%OptimizeFunctionOnNextCall(callObjectHasOwn);
assertTrue(callObjectHasOwn(medium, 'a'));
assertFalse(callObjectHasOwn(child, 'inherited'));
assertThrows(() => callObjectHasOwn(null, {
  toString() { throw new RangeError('should-not-run'); },
}), TypeError);

// shallowEqual pattern.
%PrepareFunctionForOptimization(shallowEqual);
assertTrue(shallowEqual(medium, { ...medium }));
assertFalse(shallowEqual(medium, { ...medium, h: 999 }));
assertFalse(shallowEqual(medium, small));
%OptimizeFunctionOnNextCall(shallowEqual);
assertTrue(shallowEqual(medium, { ...medium }));
assertFalse(shallowEqual(medium, { ...medium, h: 999 }));
assertFalse(shallowEqual(medium, small));
assertOptimized(shallowEqual);

// for-in reduction still works alongside fallback.
function countOwnForIn(o) {
  let c = 0;
  for (const k in o) {
    if (o.hasOwnProperty(k)) c++;
  }
  return c;
}
%PrepareFunctionForOptimization(countOwnForIn);
assertEquals(1, countOwnForIn(child));
assertEquals(9, countOwnForIn(medium));
%OptimizeFunctionOnNextCall(countOwnForIn);
assertEquals(1, countOwnForIn(child));
assertEquals(9, countOwnForIn(medium));
assertOptimized(countOwnForIn);
