// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

const setEntries = Set.prototype.entries;
const setSizeGetter = Object.getOwnPropertyDescriptor(Set.prototype, 'size').get;
const mapSizeGetter = Object.getOwnPropertyDescriptor(Map.prototype, 'size').get;

function getSetEntries(s) { return s.entries(); }
function getSetValues(s) { return s.values(); }
function getSetKeys(s) { return s.keys(); }
function callSetEntries(s) {
  void s.size;
  return setEntries.call(s);
}

function sumSet(s) {
  let sum = 0;
  for (let v of s) sum += v;
  return sum;
}

function getSetSize(s) { return s.size; }
function getMapSize(m) { return m.size; }
function callSetSize(s) {
  let dummy = s.size;
  return dummy + setSizeGetter.call(s);
}
function callMapSize(m) {
  let dummy = m.size;
  return dummy + mapSizeGetter.call(m);
}
function callSetSizeRaw(x) { return setSizeGetter.call(x); }
function callMapSizeRaw(x) { return mapSizeGetter.call(x); }

const set = new Set([10, 20, 30]);
const map = new Map([[1, 'a'], [2, 'b']]);

for (const fn of [
  getSetEntries, getSetValues, getSetKeys, callSetEntries, sumSet,
  getSetSize, getMapSize, callSetSize, callMapSize,
  callSetSizeRaw, callMapSizeRaw,
]) {
  %PrepareFunctionForOptimization(fn);
}

assertEquals([10, 10], getSetEntries(set).next().value);
assertEquals(10, getSetValues(set).next().value);
assertEquals(10, getSetKeys(set).next().value);
assertEquals([10, 10], callSetEntries(set).next().value);
assertEquals(60, sumSet(set));
assertEquals(3, getSetSize(set));
assertEquals(2, getMapSize(map));
assertEquals(6, callSetSize(set));
assertEquals(4, callMapSize(map));
assertEquals(3, callSetSizeRaw(set));
assertEquals(2, callMapSizeRaw(map));

for (const fn of [
  getSetEntries, getSetValues, getSetKeys, callSetEntries, sumSet,
  getSetSize, getMapSize, callSetSize, callMapSize,
  callSetSizeRaw, callMapSizeRaw,
]) {
  %OptimizeFunctionOnNextCall(fn);
}

let eit = getSetEntries(set);
assertEquals([10, 10], eit.next().value);
assertEquals([20, 20], eit.next().value);
assertEquals([30, 30], eit.next().value);
assertTrue(eit.next().done);

let vit = getSetValues(set);
assertEquals(10, vit.next().value);
assertEquals(20, vit.next().value);
assertEquals(30, vit.next().value);
assertTrue(vit.next().done);

let kit = getSetKeys(set);
assertEquals(10, kit.next().value);
assertEquals(20, kit.next().value);
assertEquals(30, kit.next().value);
assertTrue(kit.next().done);

let ceit = callSetEntries(set);
assertEquals([10, 10], ceit.next().value);
assertEquals([20, 20], ceit.next().value);
assertEquals([30, 30], ceit.next().value);
assertTrue(ceit.next().done);

assertEquals(60, sumSet(set));
assertEquals(3, getSetSize(set));
assertEquals(2, getMapSize(map));
assertEquals(6, callSetSize(set));
assertEquals(4, callMapSize(map));
assertEquals(3, callSetSizeRaw(set));
assertEquals(2, callMapSizeRaw(map));

// Mutation and rehashing.
for (let i = 0; i < 100; i++) {
  set.add(i);
  map.set(i, i);
}
assertEquals(100, getSetSize(set));
assertEquals(100, getMapSize(map));
set.delete(10);
map.delete(10);
assertEquals(99, getSetSize(set));
assertEquals(99, getMapSize(map));
set.clear();
map.clear();
assertEquals(0, getSetSize(set));
assertEquals(0, getMapSize(map));

// Non-collection receivers.
assertThrows(() => getSetValues({}), TypeError);
assertThrows(() => callSetEntries(map), TypeError);
assertThrows(() => callSetSizeRaw({}), TypeError);
assertThrows(() => callSetSizeRaw(map), TypeError);
assertThrows(() => callSetSizeRaw(42), TypeError);
assertThrows(() => callSetSizeRaw(null), TypeError);
assertThrows(() => callMapSizeRaw({}), TypeError);
assertThrows(() => callMapSizeRaw(set), TypeError);
assertThrows(() => callMapSizeRaw(undefined), TypeError);
assertThrows(() => getSetSize(Object.create(Set.prototype)), TypeError);
assertThrows(() => getMapSize(Object.create(Map.prototype)), TypeError);

// Cross-realm iterators preserve callee's realm prototype even when the
// receiver's map is known via a prior load or direct method call.
const realm = Realm.create();
const otherSet = Realm.eval(realm, 'new Set([1, 2])');
const otherMap = Realm.eval(realm, 'new Map([[1, 2]])');
const otherSetValues = Realm.eval(realm, 'Set.prototype.values');
const otherSetIterProto =
    Realm.eval(realm, 'Object.getPrototypeOf(new Set().values())');
const otherMapValues = Realm.eval(realm, 'Map.prototype.values');
const otherMapIterProto =
    Realm.eval(realm, 'Object.getPrototypeOf(new Map().values())');

const s2 = new Set([1]);
const m2 = new Map([[1, 2]]);
function crossRealmSetCall(x) {
  void x.size;
  return otherSetValues.call(x);
}
function crossRealmMapCall(x) {
  void x.size;
  return otherMapValues.call(x);
}
function crossRealmSetDirect(x) { return x.values(); }
function crossRealmMapDirect(x) { return x.values(); }

for (const fn of [
  crossRealmSetCall, crossRealmMapCall,
  crossRealmSetDirect, crossRealmMapDirect,
]) {
  %PrepareFunctionForOptimization(fn);
}
assertSame(otherSetIterProto, Object.getPrototypeOf(crossRealmSetCall(s2)));
assertSame(otherMapIterProto, Object.getPrototypeOf(crossRealmMapCall(m2)));
assertSame(
    otherSetIterProto, Object.getPrototypeOf(crossRealmSetDirect(otherSet)));
assertSame(
    otherMapIterProto, Object.getPrototypeOf(crossRealmMapDirect(otherMap)));

for (const fn of [
  crossRealmSetCall, crossRealmMapCall,
  crossRealmSetDirect, crossRealmMapDirect,
]) {
  %OptimizeFunctionOnNextCall(fn);
}
assertSame(otherSetIterProto, Object.getPrototypeOf(crossRealmSetCall(s2)));
assertSame(otherMapIterProto, Object.getPrototypeOf(crossRealmMapCall(m2)));
assertSame(
    otherSetIterProto, Object.getPrototypeOf(crossRealmSetDirect(otherSet)));
assertSame(
    otherMapIterProto, Object.getPrototypeOf(crossRealmMapDirect(otherMap)));
