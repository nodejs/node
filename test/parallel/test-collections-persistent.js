// Flags: --experimental-collections
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { inspect } = require('node:util');
const { setFlagsFromString } = require('node:v8');
const { runInNewContext } = require('node:vm');

common.expectWarning(
  'ExperimentalWarning',
  'node:collections/persistent is an experimental feature and might change ' +
  'at any time');

const {
  PersistentMap,
  PersistentMapBuilder,
  PersistentSet,
  PersistentSetBuilder,
} = require('node:collections/persistent');

assert.throws(() => require('collections/persistent'),
              { code: 'MODULE_NOT_FOUND' });

const sortKey = (a, b) => (String(a) < String(b) ? -1 : 1);

{
  // Empty map.
  const map = new PersistentMap();
  assert.strictEqual(map.size, 0);
  assert.strictEqual(map.get('a'), undefined);
  assert.strictEqual(map.has('a'), false);
  assert.strictEqual(map.delete('a'), map);
  assert.deepStrictEqual([...map], []);
  assert.strictEqual(Object.prototype.toString.call(map),
                     '[object PersistentMap]');
  assert.strictEqual(new PersistentMap(null).size, 0);
}

{
  // set() and delete() return new maps and leave the original unchanged.
  const empty = new PersistentMap();
  const a = empty.set('a', 1);
  const ab = a.set('b', 2);
  assert.notStrictEqual(a, empty);
  assert.strictEqual(empty.size, 0);
  assert.strictEqual(a.size, 1);
  assert.strictEqual(ab.size, 2);
  assert.strictEqual(a.has('b'), false);
  assert.strictEqual(ab.get('a'), 1);
  assert.strictEqual(ab.get('b'), 2);
  const ab2 = ab.set('a', 10);
  assert.strictEqual(ab2.size, 2);
  assert.strictEqual(ab2.get('a'), 10);
  assert.strictEqual(ab.get('a'), 1);
  const b = ab.delete('a');
  assert.strictEqual(b.size, 1);
  assert.strictEqual(b.has('a'), false);
  assert.strictEqual(ab.has('a'), true);

  // Nothing changes: the same map is returned.
  assert.strictEqual(ab.set('a', 1), ab);
  assert.strictEqual(ab.delete('c'), ab);
  // Values are compared with SameValue, so -0 replaces 0 and NaN is kept.
  const zero = empty.set('z', 0);
  assert.notStrictEqual(zero.set('z', -0), zero);
  assert.ok(Object.is(zero.set('z', -0).get('z'), -0));
  const nan = empty.set('n', NaN);
  assert.strictEqual(nan.set('n', NaN), nan);
}

{
  // Keys are compared with SameValueZero.
  const object = {};
  const fn = () => {};
  const symbol = Symbol('s');
  const keys = [
    'a', '', 1, 1.5, -1, 2 ** 40, 2 ** 31, -(2 ** 31), Number.MAX_VALUE,
    Infinity, -Infinity, NaN, 0, 1n, -1n, 2n ** 100n, -(2n ** 100n), true,
    false, null, undefined, object, fn, symbol, Symbol.for('registered'),
    Symbol.iterator, '1',
  ];
  let map = new PersistentMap();
  keys.forEach((key, i) => { map = map.set(key, i); });
  assert.strictEqual(map.size, keys.length);
  keys.forEach((key, i) => assert.strictEqual(map.get(key), i));
  assert.strictEqual(map.get(-0), map.get(0));
  assert.strictEqual(map.get(0 / 0), map.get(NaN));
  assert.strictEqual(map.get(Symbol.for('registered')),
                     keys.indexOf(Symbol.for('registered')));
  assert.strictEqual(map.has(Symbol('s')), false);
  assert.strictEqual(map.has({}), false);
  assert.strictEqual(map.has(2n ** 100n), true);
  assert.strictEqual(map.has(2n ** 101n), false);
  assert.strictEqual(map.has(1.5000000001), false);
  assert.strictEqual(map.get(1), keys.indexOf(1));
  assert.strictEqual(map.get('1'), keys.indexOf('1'));
  assert.strictEqual(map.get(1n), keys.indexOf(1n));
  // -0 is stored as +0, as in Map.
  assert.strictEqual(map.set(-0, 'x').get(0), 'x');
  assert.ok(Object.is([...new PersistentMap().set(-0, 1).keys()][0], 0));
  assert.ok(Object.is([...new PersistentMapBuilder().set(-0, 1).freeze()
    .keys()][0], 0));
}

{
  // Iteration visits each entry once. The order is unspecified, but keys(),
  // values(), entries() and forEach() agree.
  const map = PersistentMap.from(
    Array.from({ length: 1000 }, (_, i) => [`k${i}`, i]));
  const entries = [...map];
  assert.strictEqual(entries.length, 1000);
  assert.deepStrictEqual([...map.entries()], entries);
  assert.deepStrictEqual([...map.keys()], entries.map(([k]) => k));
  assert.deepStrictEqual([...map.values()], entries.map(([, v]) => v));
  assert.deepStrictEqual(new Map(entries),
                         new Map(Array.from({ length: 1000 },
                                            (_, i) => [`k${i}`, i])));
  assert.strictEqual(map[Symbol.iterator], map.entries);
  const calls = [];
  const thisArg = {};
  map.forEach(function(value, key, target) {
    assert.strictEqual(this, thisArg);
    assert.strictEqual(target, map);
    calls.push([key, value]);
  }, thisArg);
  assert.deepStrictEqual(calls, entries);
  assert.throws(() => map.forEach(), { code: 'ERR_INVALID_ARG_TYPE' });

  // Iterators.
  const iterator = map.keys();
  assert.strictEqual(Object.prototype.toString.call(iterator),
                     '[object Persistent Iterator]');
  assert.strictEqual(iterator[Symbol.iterator](), iterator);
  assert.strictEqual(map.values().map((v) => v * 2).reduce((a, b) => a + b),
                     999 * 1000);
  // A map can't change, so an iterator is unaffected by later updates, and
  // once done it stays done.
  const small = PersistentMap.from([[1, 1], [2, 2]]);
  const it = small.keys();
  it.next();
  small.set(3, 3).delete(2);
  assert.strictEqual(it.next().done, false);
  assert.deepStrictEqual(it.next(), { value: undefined, done: true });
  assert.deepStrictEqual(it.next(), { value: undefined, done: true });
  // Updates during forEach() don't affect it.
  let updated = small;
  const visited = [];
  small.forEach((value, key) => {
    visited.push(key);
    updated = updated.delete(1).set(key + 10, 0);
  });
  assert.deepStrictEqual(visited.sort(), [1, 2]);
  assert.strictEqual(updated.size, 3);
}

{
  // Constructor and from() validation.
  assert.throws(() => new PersistentMap(1), TypeError);
  assert.throws(() => new PersistentMap([1]), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => PersistentMap.from([null]),
                { code: 'ERR_INVALID_ARG_TYPE' });
  const map = new PersistentMap([['a', 1], ['a', 2], ['b', 3]]);
  assert.strictEqual(map.size, 2);
  assert.strictEqual(map.get('a'), 2);
}

{
  // Builders.
  const base = PersistentMap.from([['a', 1], ['b', 2]]);
  const builder = base.asMutable();
  assert.ok(builder instanceof PersistentMapBuilder);
  assert.strictEqual(Object.prototype.toString.call(builder),
                     '[object PersistentMapBuilder]');
  assert.strictEqual(builder.size, 2);
  // Unchanged: freeze() returns the original map.
  assert.strictEqual(builder.freeze(), base);
  assert.strictEqual(builder.set('a', 1), builder);
  assert.strictEqual(builder.delete('zz'), false);
  assert.strictEqual(builder.freeze(), base);

  assert.strictEqual(builder.set('c', 3), builder);
  assert.strictEqual(builder.delete('a'), true);
  assert.strictEqual(builder.get('c'), 3);
  assert.strictEqual(builder.has('a'), false);
  assert.strictEqual(builder.size, 2);
  const frozen = builder.freeze();
  assert.ok(frozen instanceof PersistentMap);
  assert.strictEqual(builder.freeze(), frozen);
  assert.deepStrictEqual(new Map(frozen), new Map([['b', 2], ['c', 3]]));
  // The base map is unchanged.
  assert.deepStrictEqual(new Map(base), new Map([['a', 1], ['b', 2]]));

  // The builder can still be used, and doesn't change frozen maps.
  for (let i = 0; i < 100; i++) builder.set(i, i);
  builder.set('b', 20);
  builder.delete('c');
  assert.strictEqual(builder.size, 101);
  assert.deepStrictEqual(new Map(frozen), new Map([['b', 2], ['c', 3]]));
  const second = builder.freeze();
  assert.strictEqual(second.size, 101);
  assert.strictEqual(second.get('b'), 20);
  for (let i = 0; i < 100; i++) builder.delete(i);
  assert.strictEqual(second.size, 101);
  assert.strictEqual([...second].length, 101);
  assert.strictEqual(builder.freeze().size, 1);

  const fresh = new PersistentMapBuilder();
  fresh.set('x', 1);
  assert.deepStrictEqual([...fresh.freeze()], [['x', 1]]);

  // withMutations()
  const result = base.withMutations(common.mustCall((b) => {
    assert.ok(b instanceof PersistentMapBuilder);
    b.set('z', 26).delete('a');
  }));
  assert.deepStrictEqual(new Map(result), new Map([['b', 2], ['z', 26]]));
  assert.strictEqual(base.withMutations(() => {}), base);
  assert.throws(() => base.withMutations(), { code: 'ERR_INVALID_ARG_TYPE' });
}

{
  // Randomized test against Map, with persistent updates, builder updates,
  // and snapshots that must not change. Hashes are 32 bits, so among 300000
  // random strings about 10 pairs have equal hashes, which exercises the
  // collision nodes. (Strings that only differ in a few digits rarely
  // collide, so the strings are random.)
  const kKeys = 300000;
  const unique = new Set();
  let seed = 12345;
  while (unique.size < kKeys) {
    let key = '';
    for (let j = 0; j < 8; j++) {
      seed = (Math.imul(seed, 1103515245) + 12345) >>> 0;
      key += String.fromCharCode(97 + (seed >>> 16) % 26);
    }
    unique.add(key);
  }
  const keys = [...unique];
  // Insert and delete everything, checking sizes.
  const builder = new PersistentMapBuilder();
  for (let i = 0; i < kKeys; i++) builder.set(keys[i], i);
  const full = builder.freeze();
  assert.strictEqual(full.size, kKeys);
  for (let i = 0; i < kKeys; i++) assert.strictEqual(full.get(keys[i]), i);
  let count = 0;
  for (const [key, value] of full) {
    assert.strictEqual(keys[value], key);
    count++;
  }
  assert.strictEqual(count, kKeys);
  for (let i = 0; i < kKeys; i += 2) assert.strictEqual(builder.delete(keys[i]), true);
  assert.strictEqual(builder.size, kKeys / 2);
  const half = builder.freeze();
  for (let i = 0; i < kKeys; i++) {
    assert.strictEqual(half.get(keys[i]), i % 2 ? i : undefined);
  }
  let shrinking = half;
  for (let i = 1; i < kKeys; i += 2) shrinking = shrinking.delete(keys[i]);
  assert.strictEqual(shrinking.size, 0);
  assert.deepStrictEqual([...shrinking], []);
  assert.strictEqual(full.size, kKeys);
  assert.strictEqual(half.size, kKeys / 2);
  // The builder edits the nodes it owns in place; the maps it froze before
  // must not see those edits.
  for (let i = 0; i < kKeys; i++) assert.strictEqual(full.get(keys[i]), i);

  // Mixed operations against a model.
  const pool = [];
  for (let i = 0; i < 500; i++) {
    pool.push(i % 4 === 0 ? {} : i % 4 === 1 ? i * 1.25 : `s${i}`);
  }
  const model = new Map();
  let map = new PersistentMap();
  const snapshots = [];
  for (let step = 0; step < 20000; step++) {
    const key = pool[(Math.random() * pool.length) | 0];
    const r = Math.random();
    if (r < 0.5) {
      model.set(key, step);
      map = map.set(key, step);
    } else if (r < 0.8) {
      model.delete(key);
      map = map.delete(key);
    } else {
      // A batch through a builder.
      map = map.withMutations((b) => {
        for (let j = 0; j < 10; j++) {
          const k = pool[(Math.random() * pool.length) | 0];
          if (j % 3 === 0) {
            model.delete(k);
            b.delete(k);
          } else {
            model.set(k, -j);
            b.set(k, -j);
          }
        }
      });
    }
    assert.strictEqual(map.size, model.size);
    assert.strictEqual(map.get(key), model.get(key));
    if (step % 1000 === 0) snapshots.push([map, new Map(model)]);
  }
  for (const [snapshot, expected] of snapshots) {
    assert.deepStrictEqual(new Map(snapshot), expected);
  }
}

{
  // A long-lived builder that freezes between random changes. Every frozen
  // map and set must keep its contents.
  let seed = 7;
  const random = (n) => {
    seed = (Math.imul(seed, 1103515245) + 12345) >>> 0;
    return (seed >>> 8) % n;
  };
  const mapBuilder = new PersistentMapBuilder();
  const setBuilder = new PersistentSetBuilder();
  const model = new Map();
  const frozen = [];
  for (let step = 0; step < 30000; step++) {
    const key = random(3) === 0 ? `k${random(2000)}` : random(2000);
    if (random(3) === 0) {
      assert.strictEqual(mapBuilder.delete(key), model.delete(key) || false);
      setBuilder.delete(key);
    } else {
      model.set(key, step);
      mapBuilder.set(key, step);
      setBuilder.add(key);
    }
    if (step % 997 === 0) {
      frozen.push([mapBuilder.freeze(), setBuilder.freeze(), new Map(model)]);
    }
  }
  for (const [map, set, expected] of frozen) {
    assert.deepStrictEqual(new Map(map), expected);
    assert.deepStrictEqual(new Set(set), new Set(expected.keys()));
  }
}

{
  // PersistentSet.
  const empty = new PersistentSet();
  assert.strictEqual(empty.size, 0);
  assert.strictEqual(Object.prototype.toString.call(empty),
                     '[object PersistentSet]');
  const set = PersistentSet.from([1, 2, 2, NaN, -0, 'a']);
  assert.strictEqual(set.size, 5);
  assert.strictEqual(set.has(0), true);
  assert.strictEqual(set.has(NaN), true);
  assert.strictEqual(set.has(3), false);
  assert.strictEqual(set.add(1), set);
  assert.strictEqual(set.delete(3), set);
  const added = set.add(3);
  assert.strictEqual(added.size, 6);
  assert.strictEqual(set.has(3), false);
  const removed = added.delete(1);
  assert.strictEqual(removed.size, 5);
  assert.strictEqual(removed.has(1), false);
  assert.strictEqual(added.has(1), true);

  const values = [...set];
  assert.deepStrictEqual(values.slice().sort(sortKey),
                         [0, 1, 2, NaN, 'a'].sort(sortKey));
  assert.deepStrictEqual([...set.keys()], values);
  assert.strictEqual(set.keys, set.values);
  assert.strictEqual(set[Symbol.iterator], set.values);
  assert.deepStrictEqual([...set.entries()], values.map((v) => [v, v]));
  const calls = [];
  set.forEach(function(value, key, target) {
    assert.strictEqual(this, undefined);
    assert.strictEqual(target, set);
    calls.push([value, key]);
  });
  assert.deepStrictEqual(calls, values.map((v) => [v, v]));

  const builder = set.asMutable();
  assert.ok(builder instanceof PersistentSetBuilder);
  assert.strictEqual(builder.freeze(), set);
  assert.strictEqual(builder.add(1), builder);
  assert.strictEqual(builder.freeze(), set);
  builder.add(10);
  assert.strictEqual(builder.delete(2), true);
  assert.strictEqual(builder.delete(2), false);
  assert.strictEqual(builder.has(10), true);
  assert.strictEqual(builder.size, 5);
  const frozen = builder.freeze();
  assert.deepStrictEqual(new Set(frozen), new Set([0, 1, NaN, 'a', 10]));
  assert.strictEqual(set.has(2), true);
  assert.strictEqual(set.withMutations(() => {}), set);
  assert.deepStrictEqual([...empty.withMutations((b) => b.add('x'))], ['x']);
  assert.deepStrictEqual([...new PersistentSetBuilder().add(1).freeze()], [1]);

  // Randomized test against Set.
  const model = new Set();
  let pset = new PersistentSet();
  for (let step = 0; step < 20000; step++) {
    const value = (Math.random() * 2000) | 0;
    if (Math.random() < 0.6) {
      model.add(value);
      pset = pset.add(value);
    } else {
      model.delete(value);
      pset = pset.delete(value);
    }
    assert.strictEqual(pset.size, model.size);
    assert.strictEqual(pset.has(value), model.has(value));
  }
  assert.deepStrictEqual(new Set(pset), model);
}

{
  // inspect()
  const map = PersistentMap.from([['a', 1]]);
  assert.strictEqual(inspect(map), "PersistentMap(1) { 'a' => 1 }");
  assert.strictEqual(inspect(new PersistentMap()), 'PersistentMap(0) {}');
  assert.strictEqual(inspect({ a: { b: map } }, { depth: 1 }),
                     '{ a: { b: [PersistentMap] } }');
  assert.strictEqual(inspect(map.asMutable()),
                     "PersistentMapBuilder(1) { 'a' => 1 }");
  assert.strictEqual(inspect(PersistentSet.from([1])), 'PersistentSet(1) { 1 }');
  assert.strictEqual(inspect(new PersistentSetBuilder()),
                     'PersistentSetBuilder(0) {}');
}

{
  // A lookup does not keep a map or a set alive.
  setFlagsFromString('--expose-gc');
  const gc = runInNewContext('gc');
  const refs = [];
  (() => {
    const map = PersistentMap.from([['a', {}], ['b', {}]]);
    refs.push(new WeakRef(map.get('a')));
    const builder = map.asMutable();
    refs.push(new WeakRef(builder.get('b')));
    const value = {};
    PersistentSet.from([value]).has(value);
    refs.push(new WeakRef(value));
  })();
  // A WeakRef keeps its target alive until the end of the current job.
  setImmediate(common.mustCall(() => {
    gc();
    for (const ref of refs) assert.strictEqual(ref.deref(), undefined);
  }));
}

{
  // Each change leaves the earlier versions as they were.
  let seed = 7;
  const random = (n) => {
    seed = (seed * 1103515245 + 12345) % 2147483648;
    return seed % n;
  };
  let map = new PersistentMap();
  let set = new PersistentSet();
  const model = new Map();
  const versions = [];
  for (let i = 0; i < 6000; i++) {
    const key = random(3) === 0 ? `k${random(1500)}` : random(1500);
    if (random(5) < (i < 3000 ? 1 : 4)) {
      map = map.delete(key);
      set = set.delete(key);
      model.delete(key);
    } else {
      map = map.set(key, i);
      set = set.add(key);
      model.set(key, i);
    }
    if (i % 500 === 0) versions.push([map, set, new Map(model)]);
  }
  versions.push([map, set, model]);
  for (const { 0: map, 1: set, 2: model } of versions) {
    assert.strictEqual(map.size, model.size);
    assert.strictEqual(set.size, model.size);
    assert.deepStrictEqual(new Map(map), model);
    assert.deepStrictEqual(new Set(set), new Set(model.keys()));
    for (const { 0: key, 1: value } of model) {
      assert.strictEqual(map.get(key), value);
      assert.strictEqual(set.has(key), true);
    }
  }
}
