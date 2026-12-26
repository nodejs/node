// Flags: --experimental-collections
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { setImmediate } = require('node:timers/promises');
const { inspect } = require('node:util');
const { setFlagsFromString } = require('node:v8');
const { runInNewContext } = require('node:vm');

common.expectWarning(
  'ExperimentalWarning',
  'node:collections/weak is an experimental feature and might change at ' +
  'any time');

const {
  IterableWeakSet,
  WeakValueMap,
} = require('node:collections/weak');

assert.throws(() => require('collections/weak'), { code: 'MODULE_NOT_FOUND' });

const invalidValues = [undefined, null, 1, 'a', true, 1n];

{
  // WeakValueMap works as a Map while its values are alive.
  const map = new WeakValueMap();
  const [a, b, c] = [{ a: 1 }, () => {}, Symbol('c')];
  assert.strictEqual(map.count(), 0);
  assert.strictEqual(map.get('a'), undefined);
  assert.strictEqual(map.has('a'), false);
  assert.strictEqual(map.delete('a'), false);
  assert.strictEqual(map.set('a', a), map);
  map.set(NaN, b).set(-0, c);
  assert.strictEqual(map.get('a'), a);
  assert.strictEqual(map.get(NaN), b);
  assert.strictEqual(map.get(0), c);
  assert.strictEqual(map.has('a'), true);
  assert.strictEqual(map.has('b'), false);
  assert.strictEqual(map.count(), 3);
  assert.deepStrictEqual([...map], [['a', a], [NaN, b], [0, c]]);
  assert.deepStrictEqual([...map.keys()], ['a', NaN, 0]);
  assert.deepStrictEqual([...map.values()], [a, b, c]);
  assert.strictEqual(WeakValueMap.prototype[Symbol.iterator],
                     WeakValueMap.prototype.entries);

  // Replacing a value keeps the position of the key.
  map.set('a', b).set('a', b);
  assert.deepStrictEqual([...map], [['a', b], [NaN, b], [0, c]]);
  assert.strictEqual(map.delete('a'), true);
  assert.strictEqual(map.delete('a'), false);
  map.set('a', a);
  assert.deepStrictEqual([...map.keys()], [NaN, 0, 'a']);

  const copy = WeakValueMap.from(map);
  map.clear();
  assert.strictEqual(map.count(), 0);
  assert.deepStrictEqual([...map], []);
  assert.deepStrictEqual([...copy.keys()], [NaN, 0, 'a']);
  map.set('a', a);
  assert.strictEqual(map.get('a'), a);
  assert.strictEqual(map.delete('a'), true);

  // There is no size, as it could only be an upper bound.
  assert.strictEqual('size' in map, false);

  for (const value of invalidValues) {
    assert.throws(() => copy.set('a', value), { code: 'ERR_INVALID_ARG_TYPE' });
  }
  assert.throws(() => copy.set('a', Symbol.for('a')),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.strictEqual(copy.get('a'), a);
  assert.throws(() => WeakValueMap.from(5), TypeError);
}

{
  // IterableWeakSet works as a Set while its values are alive.
  const set = new IterableWeakSet();
  const [a, b, c] = [{ a: 1 }, () => {}, Symbol('c')];
  assert.strictEqual(set.count(), 0);
  assert.strictEqual(set.delete(a), false);
  assert.strictEqual(set.add(a), set);
  set.add(b).add(c).add(a);
  assert.strictEqual(set.count(), 3);
  assert.strictEqual(set.has(a), true);
  assert.strictEqual(set.has({ a: 1 }), false);
  assert.deepStrictEqual([...set], [a, b, c]);
  assert.deepStrictEqual([...set.entries()], [[a, a], [b, b], [c, c]]);
  assert.strictEqual(IterableWeakSet.prototype[Symbol.iterator],
                     IterableWeakSet.prototype.values);
  assert.strictEqual(IterableWeakSet.prototype.keys,
                     IterableWeakSet.prototype.values);
  assert.strictEqual(set.delete(a), true);
  assert.strictEqual(set.has(a), false);
  set.add(a);
  assert.deepStrictEqual([...set], [b, c, a]);

  const copy = IterableWeakSet.from(set);
  set.clear();
  assert.strictEqual(set.count(), 0);
  assert.strictEqual(set.has(a), false);
  assert.strictEqual(set.delete(a), false);
  assert.deepStrictEqual([...copy], [b, c, a]);
  set.add(a);
  assert.deepStrictEqual([...set], [a]);
  assert.strictEqual('size' in set, false);

  for (const value of invalidValues) {
    assert.throws(() => set.add(value), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.strictEqual(set.has(value), false);
    assert.strictEqual(set.delete(value), false);
  }
  assert.throws(() => set.add(Symbol.for('a')),
                { code: 'ERR_INVALID_ARG_VALUE' });
}

{
  // forEach(), and iterators, which are live.
  const [a, b, c] = [{ a: 1 }, { b: 1 }, { c: 1 }];
  const map = WeakValueMap.from([[1, a], [2, b]]);
  const set = IterableWeakSet.from([a, b]);
  const thisArg = {};
  const calls = [];
  map.forEach(function(value, key, object) {
    assert.strictEqual(this, thisArg);
    assert.strictEqual(object, map);
    calls.push([key, value]);
    if (key === 1) map.delete(2);
    if (key === 1) map.set(3, c);
  }, thisArg);
  assert.deepStrictEqual(calls, [[1, a], [3, c]]);
  calls.length = 0;
  set.forEach(function(value, same, object) {
    assert.strictEqual(this, thisArg);
    assert.strictEqual(value, same);
    assert.strictEqual(object, set);
    calls.push(value);
    if (value === a) set.delete(b);
    if (value === a) set.add(c);
  }, thisArg);
  assert.deepStrictEqual(calls, [a, c]);
  for (const [structure, add] of [
    [map, (value) => map.set(value, value)],
    [set, (value) => set.add(value)],
  ]) {
    assert.throws(() => structure.forEach(), { code: 'ERR_INVALID_ARG_TYPE' });
    const iterator = structure.values();
    assert.strictEqual(iterator.next().value, a);
    assert.strictEqual(iterator.next().value, c);
    add(b);
    assert.strictEqual(iterator.next().value, b);
    assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });
    add({});
    assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });
  }
}

{
  // Inspection.
  const value = { a: 1 };
  const map = WeakValueMap.from([['x', value]]);
  const set = IterableWeakSet.from([value]);
  assert.strictEqual(inspect(map), "WeakValueMap(1) { 'x' => { a: 1 } }");
  assert.strictEqual(inspect(set), 'IterableWeakSet(1) [ { a: 1 } ]');
  assert.strictEqual(inspect({ a: { b: map } }, { depth: 1 }),
                     '{ a: { b: [WeakValueMap] } }');
  assert.strictEqual(inspect({ a: { b: set } }, { depth: 1 }),
                     '{ a: { b: [IterableWeakSet] } }');
  assert.strictEqual(Object.prototype.toString.call(map),
                     '[object WeakValueMap]');
  assert.strictEqual(Object.prototype.toString.call(set),
                     '[object IterableWeakSet]');
  assert.strictEqual(Object.prototype.toString.call(map.values()),
                     '[object WeakValueMap Iterator]');
  assert.strictEqual(Object.prototype.toString.call(set.values()),
                     '[object IterableWeakSet Iterator]');
}

setFlagsFromString('--expose-gc');
const gc = runInNewContext('gc');

// Collects what is unreachable, and lets finalizers run. A WeakRef keeps its
// value alive until the job in which it was created or read ends.
async function collect() {
  for (let i = 0; i < 4; i++) {
    await setImmediate();
    gc();
  }
  await setImmediate();
}

async function testCollected() {
  const kept = { kept: true };
  const map = new WeakValueMap();
  const set = new IterableWeakSet();
  map.set('first', {}).set('kept', kept).set('last', {});
  set.add({}).add(kept).add({});
  const mapIterator = map.entries();
  const setIterator = set.values();
  await setImmediate();
  gc();
  // Whether or not the finalizers have been called.
  for (let i = 0; i < 2; i++) {
    assert.strictEqual(map.get('first'), undefined);
    assert.strictEqual(map.has('last'), false);
    assert.strictEqual(map.count(), 1);
    assert.strictEqual(set.count(), 1);
    assert.deepStrictEqual([...map], [['kept', kept]]);
    assert.deepStrictEqual([...map.keys()], ['kept']);
    assert.deepStrictEqual([...set], [kept]);
    assert.strictEqual(inspect(map), "WeakValueMap(1) { 'kept' => { kept: true } }");
    assert.strictEqual(inspect(set), 'IterableWeakSet(1) [ { kept: true } ]');
    const values = [];
    map.forEach((value) => values.push(value));
    set.forEach((value) => values.push(value));
    assert.deepStrictEqual(values, [kept, kept]);
    if (i === 0) assert.strictEqual(map.delete('last'), false);
    await collect();
  }
  // Iterators don't keep the values that they have not returned alive.
  assert.deepStrictEqual([...mapIterator], [['kept', kept]]);
  assert.deepStrictEqual([...setIterator], [kept]);
}

// A finalizer for an old value does not delete its replacement.
async function testReplaced() {
  const map = new WeakValueMap();
  const kept = { kept: true };
  const replacement = { replacement: true };
  map.set('a', {}).set('b', {}).set('c', kept).set('d', {});
  await setImmediate();
  // The finalizers for the values are called in a later job.
  gc();
  map.set('a', replacement);
  map.delete('b');
  map.set('b', replacement);
  // A key whose value has been collected is absent, so these are last.
  assert.deepStrictEqual([...map.keys()], ['c', 'a', 'b']);
  await collect();
  assert.deepStrictEqual([...map],
                         [['c', kept], ['a', replacement], ['b', replacement]]);

  // The same after clear().
  map.set('a', {});
  await setImmediate();
  gc();
  map.clear();
  map.set('a', replacement);
  await collect();
  assert.strictEqual(map.get('a'), replacement);
}

// Keys are released once their values have been collected, without any call to a
// method of the map.
async function testKeysReleased() {
  const map = new WeakValueMap();
  const keyRef = (() => {
    const key = { large: 'key' };
    map.set(key, {});
    return new WeakRef(key);
  })();
  await collect();
  await collect();
  assert.strictEqual(keyRef.deref(), undefined);
  assert.strictEqual(map.count(), 0);
}

// A value that lives long does not keep the structures that it was in alive, nor
// memory for each time that it was added.
async function testLongLived() {
  const value = {};
  const refs = (() => {
    const map = WeakValueMap.from([['a', value]]);
    const set = IterableWeakSet.from([value]);
    return [new WeakRef(map), new WeakRef(set)];
  })();
  await collect();
  assert.deepStrictEqual(refs.map((ref) => ref.deref()), [undefined, undefined]);

  const map = new WeakValueMap();
  const set = new IterableWeakSet();
  const others = [{}, {}];
  await collect();
  const before = process.memoryUsage().heapUsed;
  for (let i = 0; i < 100_000; i++) {
    map.set('replaced', others[i % 2]);
    map.set('deleted', value);
    map.delete('deleted');
    set.add(value);
    set.delete(value);
  }
  await collect();
  const grown = process.memoryUsage().heapUsed - before;
  // Without unregistering, each round takes several hundred bytes.
  assert.ok(grown < 10e6, `${grown} bytes`);
  assert.strictEqual(map.get('replaced'), others[1]);
  assert.strictEqual(set.has(value), false);
}

(async () => {
  await testCollected();
  await testReplaced();
  await testKeysReleased();
  await testLongLived();
})().then(common.mustCall());
