// Flags: --experimental-collections
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { inspect } = require('node:util');

common.expectWarning(
  'ExperimentalWarning',
  'node:collections/multimap is an experimental feature and might change at ' +
  'any time');

const {
  BiMap,
  Counter,
  KeyIndex,
  MultiMap,
  SetMultiMap,
} = require('node:collections/multimap');

assert.throws(() => require('collections/multimap'),
              { code: 'MODULE_NOT_FOUND' });

let seed = 1;
function random(n) {
  seed = (seed * 1103515245 + 12345) % 2147483648;
  return seed % n;
}

// MultiMap

{
  const multiMap = new MultiMap();
  assert.strictEqual(multiMap.size, 0);
  assert.strictEqual(multiMap.keyCount, 0);
  assert.deepStrictEqual(multiMap.get('a'), []);
  assert.strictEqual(multiMap.has('a'), false);
  assert.strictEqual(multiMap.count('a'), 0);
  assert.strictEqual(multiMap.delete('a'), false);
  assert.deepStrictEqual([...multiMap], []);
  assert.strictEqual(Object.prototype.toString.call(multiMap),
                     '[object MultiMap]');

  assert.strictEqual(multiMap.add('a', 1), multiMap);
  multiMap.add('b', 2).add('a', 3).add('a', 1);
  assert.strictEqual(multiMap.size, 4);
  assert.strictEqual(multiMap.keyCount, 2);
  assert.deepStrictEqual(multiMap.get('a'), [1, 3, 1]);
  assert.strictEqual(multiMap.count('a'), 3);
  // get() returns a copy.
  multiMap.get('a').push(4);
  assert.deepStrictEqual(multiMap.get('a'), [1, 3, 1]);
  assert.strictEqual(multiMap.has('a'), true);
  assert.strictEqual(multiMap.has('a', 3), true);
  assert.strictEqual(multiMap.has('a', 2), false);
  assert.strictEqual(multiMap.has('a', undefined), false);
  assert.strictEqual(multiMap.has('c', undefined), false);
  // delete(key, value) removes the first occurrence.
  assert.strictEqual(multiMap.delete('a', 1), true);
  assert.deepStrictEqual(multiMap.get('a'), [3, 1]);
  assert.strictEqual(multiMap.delete('a', 2), false);
  assert.strictEqual(multiMap.delete('b', 3), false);
  assert.strictEqual(multiMap.delete('c', 3), false);
  assert.strictEqual(multiMap.size, 3);
  // Removing the last value of a key removes the key.
  assert.strictEqual(multiMap.delete('b', 2), true);
  assert.strictEqual(multiMap.has('b'), false);
  assert.strictEqual(multiMap.keyCount, 1);
  // delete(key) removes all values.
  assert.strictEqual(multiMap.delete('a'), true);
  assert.strictEqual(multiMap.size, 0);
  assert.strictEqual(multiMap.keyCount, 0);
  multiMap.add('x', 1).add('y', 2);
  multiMap.clear();
  assert.strictEqual(multiMap.size, 0);
  assert.deepStrictEqual([...multiMap.keys()], []);
}

{
  // Keys are compared as by Map, values with SameValueZero.
  const multiMap = new MultiMap();
  multiMap.add(NaN, NaN).add(-0, -0).add(0, 1);
  assert.deepStrictEqual(multiMap.get(NaN), [NaN]);
  assert.strictEqual(multiMap.has(NaN, NaN), true);
  assert.strictEqual(multiMap.count(0), 2);
  assert.strictEqual(multiMap.has(0, 0), true);
  assert.strictEqual(multiMap.delete(+0, 0), true);
  assert.deepStrictEqual(multiMap.get(-0), [1]);
  assert.strictEqual(multiMap.delete(NaN, NaN), true);
  assert.strictEqual(multiMap.keyCount, 1);
}

{
  // Iteration, forEach() and inspect().
  const multiMap = MultiMap.from([['a', 1], ['b', 2], ['a', 3]]);
  assert.deepStrictEqual([...multiMap], [['a', 1], ['a', 3], ['b', 2]]);
  assert.deepStrictEqual([...multiMap.entries()], [...multiMap]);
  assert.strictEqual(multiMap[Symbol.iterator], multiMap.entries);
  assert.deepStrictEqual([...multiMap.keys()], ['a', 'b']);
  assert.deepStrictEqual([...multiMap.values()], [1, 3, 2]);
  const iterator = multiMap.values();
  assert.strictEqual(Object.prototype.toString.call(iterator),
                     '[object MultiMap Iterator]');
  assert.strictEqual(Object.prototype.toString.call(multiMap.keys()),
                     '[object MultiMap Iterator]');
  assert.strictEqual(iterator[Symbol.iterator](), iterator);
  assert.deepStrictEqual(multiMap.values().map((v) => v * 2).toArray(),
                         [2, 6, 4]);
  const calls = [];
  const thisArg = {};
  multiMap.forEach(function(value, key, target) {
    assert.strictEqual(this, thisArg);
    assert.strictEqual(target, multiMap);
    calls.push([key, value]);
  }, thisArg);
  assert.deepStrictEqual(calls, [['a', 1], ['a', 3], ['b', 2]]);
  assert.throws(() => multiMap.forEach(), { code: 'ERR_INVALID_ARG_TYPE' });

  assert.strictEqual(inspect(multiMap),
                     "MultiMap(3) { 'a' => [ 1, 3 ], 'b' => [ 2 ] }");
  assert.strictEqual(inspect(new MultiMap()), 'MultiMap(0) {}');
  assert.strictEqual(inspect({ a: { b: multiMap } }, { depth: 1 }),
                     '{ a: { b: [MultiMap] } }');
}

{
  // Iterators are live.
  const multiMap = MultiMap.from([['a', 1], ['a', 2], ['a', 3], ['b', 4]]);
  const iterator = multiMap.entries();
  assert.deepStrictEqual(iterator.next().value, ['a', 1]);
  // Removing the current value, and a value ahead of the iterator.
  multiMap.delete('a', 1);
  multiMap.delete('a', 3);
  // Values added to the current key and new keys are visited.
  multiMap.add('a', 5);
  multiMap.add('c', 6);
  assert.deepStrictEqual(iterator.next().value, ['a', 2]);
  // Removing values before the current one.
  multiMap.add('a', 7);
  multiMap.delete('a', 2);
  assert.deepStrictEqual(iterator.next().value, ['a', 5]);
  // Deleting the current key skips the rest of its values.
  multiMap.delete('a');
  assert.deepStrictEqual(iterator.toArray(), [['b', 4], ['c', 6]]);
  multiMap.add('d', 8);
  assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });

  // A value added to a key that the iterator has passed is not visited.
  const passed = MultiMap.from([['a', 1], ['b', 2]]);
  const passedIterator = passed.values();
  passedIterator.next();
  passedIterator.next();
  passed.add('a', 3);
  assert.deepStrictEqual(passedIterator.next(),
                         { value: undefined, done: true });

  // Removing every value while iterating.
  const all = MultiMap.from([['a', 1], ['a', 2], ['b', 3], ['b', 4]]);
  const visited = [];
  for (const [key, value] of all) {
    visited.push(value);
    all.delete(key, value);
  }
  assert.deepStrictEqual(visited, [1, 2, 3, 4]);
  assert.strictEqual(all.size, 0);

  // clear() while iterating: pairs added after it are visited.
  const cleared = MultiMap.from([['a', 1], ['a', 2]]);
  const clearedIterator = cleared.values();
  clearedIterator.next();
  cleared.clear();
  cleared.add('a', 3);
  assert.deepStrictEqual([...clearedIterator], [3]);

  // forEach() follows the same rules.
  const each = MultiMap.from([['a', 1], ['a', 2], ['a', 3]]);
  const eachVisited = [];
  each.forEach((value, key) => {
    eachVisited.push(value);
    each.delete(key, value);
    if (value === 1) each.add('a', 4);
  });
  assert.deepStrictEqual(eachVisited, [1, 2, 3, 4]);

  // return() closes an iterator.
  const closing = MultiMap.from([['a', 1], ['a', 2]]);
  const closingIterator = closing.values();
  closingIterator.next();
  assert.deepStrictEqual(closingIterator.return(),
                         { value: undefined, done: true });
  assert.deepStrictEqual(closingIterator.next(),
                         { value: undefined, done: true });

  // A paused iterator throws once more values have been removed than the
  // log holds.
  const paused = MultiMap.from([['a', 0], ['a', 1]]);
  const pausedIterator = paused.values();
  pausedIterator.next();
  for (let i = 0; i < 8000; i++) {
    paused.add('a', 2);
    paused.delete('a', 2);
  }
  assert.strictEqual(pausedIterator.next().value, 1);
  for (let i = 0; i < 9000; i++) {
    paused.add('a', 2);
    paused.delete('a', 2);
  }
  assert.throws(() => pausedIterator.next(), { code: 'ERR_INVALID_STATE' });
}

{
  // A randomized test against a Map of arrays, with an iterator that is
  // advanced while the MultiMap changes.
  const multiMap = new MultiMap();
  const model = new Map();
  let size = 0;
  for (let round = 0; round < 20; round++) {
    const iterator = multiMap.entries();
    const visited = [];
    for (let i = 0; i < 300; i++) {
      const key = random(8);
      const value = random(4);
      switch (random(5)) {
        case 0:
        case 1:
          multiMap.add(key, value);
          if (!model.has(key)) model.set(key, []);
          model.get(key).push(value);
          size++;
          break;
        case 2: {
          const values = model.get(key);
          const index = values ? values.indexOf(value) : -1;
          assert.strictEqual(multiMap.delete(key, value), index !== -1);
          if (index !== -1) {
            values.splice(index, 1);
            size--;
            if (values.length === 0) model.delete(key);
          }
          break;
        }
        case 3:
          if (random(10) === 0) {
            assert.strictEqual(multiMap.delete(key), model.has(key));
            size -= model.get(key)?.length ?? 0;
            model.delete(key);
          }
          break;
        default: {
          const result = iterator.next();
          if (!result.done) visited.push(result.value);
        }
      }
      assert.strictEqual(multiMap.size, size);
      assert.strictEqual(multiMap.keyCount, model.size);
    }
    // Every pair the iterator returned was in the map when it was
    // returned, so it was added at some point; check the final contents.
    for (const [key, value] of visited) {
      assert.ok(Number.isInteger(key) && Number.isInteger(value));
    }
    iterator.return();
    const expected = [];
    for (const [key, values] of model) {
      for (const value of values) expected.push([key, value]);
    }
    assert.deepStrictEqual([...multiMap], expected);
  }
}

{
  // A paused iterator never repeats or skips a pair that stays in the map.
  for (let round = 0; round < 50; round++) {
    const multiMap = new MultiMap();
    for (let i = 0; i < 20; i++) multiMap.add(random(4), { i });
    const iterator = multiMap.entries();
    const seen = new Set();
    const removed = new Set();
    for (;;) {
      const result = iterator.next();
      if (result.done) break;
      const [key, value] = result.value;
      assert.ok(!seen.has(value));
      assert.ok(!removed.has(value));
      seen.add(value);
      // Remove a random value of a random key.
      const victimKey = random(4);
      const values = multiMap.get(victimKey);
      if (values.length > 0) {
        const victim = values[random(values.length)];
        multiMap.delete(victimKey, victim);
        removed.add(victim);
      }
      assert.strictEqual(typeof key, 'number');
    }
    for (const [, value] of multiMap) {
      assert.ok(seen.has(value), 'a pair that stayed was skipped');
    }
  }
}

{
  // valuesOf() visits the values of one key, and follows changes.
  const multiMap = MultiMap.from([['a', 1], ['b', 2], ['a', 3], ['a', 1]]);
  assert.deepStrictEqual([...multiMap.valuesOf('a')], [1, 3, 1]);
  assert.deepStrictEqual([...multiMap.valuesOf('c')], []);
  assert.strictEqual(Object.prototype.toString.call(multiMap.valuesOf('a')),
                     '[object MultiMap Iterator]');
  let iterator = multiMap.valuesOf('a');
  assert.strictEqual(iterator.next().value, 1);
  multiMap.delete('a', 1);
  multiMap.add('a', 4).add('b', 5);
  assert.deepStrictEqual(iterator.toArray(), [3, 1, 4]);
  multiMap.add('a', 6);
  assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });
  // Removing the key or everything ends the iterator, even if the key is
  // added again.
  for (const remove of [() => multiMap.delete('a'), () => multiMap.clear()]) {
    iterator = multiMap.valuesOf('a');
    iterator.next();
    remove();
    multiMap.add('a', 7).add('a', 8);
    assert.deepStrictEqual(iterator.toArray(), []);
  }
  // Each value can remove itself.
  for (const value of multiMap.valuesOf('a')) {
    assert.strictEqual(multiMap.delete('a', value), true);
  }
  assert.strictEqual(multiMap.has('a'), false);
}

// SetMultiMap

{
  const map = new SetMultiMap();
  assert.strictEqual(map.size, 0);
  assert.strictEqual(map.keyCount, 0);
  assert.deepStrictEqual(map.get('a'), new Set());
  assert.strictEqual(map.has('a'), false);
  assert.strictEqual(map.has('a', undefined), false);
  assert.strictEqual(map.count('a'), 0);
  assert.strictEqual(map.delete('a'), false);
  assert.strictEqual(map.delete('a', 1), false);
  assert.deepStrictEqual([...map], []);
  assert.strictEqual(Object.prototype.toString.call(map),
                     '[object SetMultiMap]');

  // Adding a value again does nothing, and keeps its position.
  assert.strictEqual(map.add('a', 1), map);
  map.add('b', 2).add('a', 3).add('a', 1);
  assert.strictEqual(map.size, 3);
  assert.strictEqual(map.keyCount, 2);
  assert.strictEqual(map.count('a'), 2);
  assert.deepStrictEqual([...map.get('a')], [1, 3]);
  // get() returns a copy, which is an ordinary Set.
  const copy = map.get('a');
  assert.strictEqual(Object.getPrototypeOf(copy), Set.prototype);
  copy.add(4);
  copy.delete(1);
  assert.deepStrictEqual([...map.get('a')], [1, 3]);
  assert.strictEqual(map.size, 3);
  assert.strictEqual(map.has('a'), true);
  assert.strictEqual(map.has('a', 3), true);
  assert.strictEqual(map.has('a', 2), false);
  assert.strictEqual(map.has('a', undefined), false);
  assert.strictEqual(map.delete('a', 2), false);
  assert.strictEqual(map.delete('a', undefined), false);
  assert.strictEqual(map.delete('a', 1), true);
  assert.strictEqual(map.delete('a', 1), false);
  assert.strictEqual(map.size, 2);
  // Removing the last value of a key removes the key.
  assert.strictEqual(map.delete('b', 2), true);
  assert.strictEqual(map.has('b'), false);
  assert.strictEqual(map.keyCount, 1);
  // delete(key) removes all values.
  map.add('a', undefined);
  assert.strictEqual(map.has('a', undefined), true);
  assert.strictEqual(map.delete('a'), true);
  assert.strictEqual(map.size, 0);
  assert.strictEqual(map.keyCount, 0);
  map.add('x', 1).add('y', 2);
  map.clear();
  assert.strictEqual(map.size, 0);
  assert.deepStrictEqual([...map.keys()], []);
}

{
  // Keys are compared as by Map, values as by Set.
  const map = new SetMultiMap();
  map.add(NaN, NaN).add(NaN, NaN).add(-0, -0).add(0, 0);
  assert.strictEqual(map.size, 2);
  assert.strictEqual(map.has(NaN, NaN), true);
  assert.deepStrictEqual([...map], [[NaN, NaN], [0, 0]]);
}

{
  // Iteration, forEach() and inspect().
  const map = SetMultiMap.from([['a', 1], ['b', 2], ['a', 3], ['a', 1]]);
  assert.deepStrictEqual([...map], [['a', 1], ['a', 3], ['b', 2]]);
  assert.strictEqual(map[Symbol.iterator], map.entries);
  assert.deepStrictEqual([...map.keys()], ['a', 'b']);
  assert.deepStrictEqual([...map.values()], [1, 3, 2]);
  assert.deepStrictEqual([...map.valuesOf('a')], [1, 3]);
  assert.deepStrictEqual([...map.valuesOf('c')], []);
  for (const iterator of [map.keys(), map.values(), map.valuesOf('a')]) {
    assert.strictEqual(Object.prototype.toString.call(iterator),
                       '[object SetMultiMap Iterator]');
    assert.strictEqual(iterator[Symbol.iterator](), iterator);
  }
  const calls = [];
  const thisArg = {};
  map.forEach(function(value, key, target) {
    assert.strictEqual(this, thisArg);
    assert.strictEqual(target, map);
    calls.push([key, value]);
  }, thisArg);
  assert.deepStrictEqual(calls, [['a', 1], ['a', 3], ['b', 2]]);
  assert.throws(() => map.forEach(), { code: 'ERR_INVALID_ARG_TYPE' });

  assert.strictEqual(
    inspect(map),
    "SetMultiMap(3) { 'a' => Set(2) { 1, 3 }, 'b' => Set(1) { 2 } }");
  assert.strictEqual(inspect(new SetMultiMap()), 'SetMultiMap(0) {}');
  assert.strictEqual(inspect({ a: { b: map } }, { depth: 1 }),
                     '{ a: { b: [SetMultiMap] } }');
}

{
  // valuesOf() ends when the key or everything is removed, even if the key is
  // added again.
  const map = new SetMultiMap();
  const removals = [
    () => map.delete('a'),
    () => map.clear(),
    () => [...map.valuesOf('a')].forEach((value) => map.delete('a', value)),
  ];
  for (const remove of removals) {
    map.add('a', 1).add('a', 2).add('b', 1);
    const iterator = map.valuesOf('a');
    assert.strictEqual(iterator.next().value, 1);
    remove();
    map.add('a', 3);
    assert.deepStrictEqual(iterator.toArray(), []);
    assert.deepStrictEqual([...map.valuesOf('a')], [3]);
    map.clear();
  }
  // It follows other changes.
  map.add('a', 1).add('a', 2).add('a', 3);
  const seen = [];
  for (const value of map.valuesOf('a')) {
    seen.push(value);
    if (value === 1) map.delete('a', 2);
    if (value === 3) map.add('a', 4);
    map.delete('a', value);
  }
  assert.deepStrictEqual(seen, [1, 3, 4]);
}

{
  // clear() in forEach(): only pairs added after it are visited.
  const map = SetMultiMap.from([['a', 1], ['a', 2], ['b', 3]]);
  const seen = [];
  map.forEach((value, key) => {
    seen.push([key, value]);
    if (value === 1) {
      map.clear();
      map.add('a', 4).add('c', 5);
    }
  });
  assert.deepStrictEqual(seen, [['a', 1], ['a', 4], ['c', 5]]);
}

{
  // A randomized test against a MultiMap that is only given new values, with
  // an iterator of each that is advanced while they change.
  const map = new SetMultiMap();
  const model = new MultiMap();
  let iterators = [map.entries(), model.entries()];
  for (let i = 0; i < 20000; i++) {
    const key = random(8);
    const value = random(12);
    const op = random(100);
    if (op < 45) {
      map.add(key, value);
      if (!model.has(key, value)) model.add(key, value);
    } else if (op < 80) {
      assert.strictEqual(map.delete(key, value), model.delete(key, value));
    } else if (op < 84) {
      assert.strictEqual(map.delete(key), model.delete(key));
    } else if (op === 84) {
      map.clear();
      model.clear();
    } else {
      const result = iterators[0].next();
      assert.deepStrictEqual(result, iterators[1].next());
      if (result.done) {
        iterators = random(2) === 0 ?
          [map.entries(), model.entries()] :
          [map.valuesOf(key), model.valuesOf(key)];
      }
    }
    assert.strictEqual(map.size, model.size);
    assert.strictEqual(map.keyCount, model.keyCount);
    assert.strictEqual(map.count(key), model.count(key));
    assert.strictEqual(map.has(key, value), model.has(key, value));
    if (i % 100 === 0) assert.deepStrictEqual([...map], [...model]);
  }
}

// BiMap

{
  const biMap = new BiMap();
  assert.strictEqual(biMap.size, 0);
  assert.strictEqual(Object.prototype.toString.call(biMap), '[object BiMap]');
  assert.strictEqual(biMap.set('a', 1), biMap);
  biMap.set('b', 2);
  assert.strictEqual(biMap.get('a'), 1);
  assert.strictEqual(biMap.getKey(2), 'b');
  assert.strictEqual(biMap.has('a'), true);
  assert.strictEqual(biMap.hasValue(1), true);
  assert.strictEqual(biMap.hasValue('a'), false);
  // Setting a key to a value that another key has removes that pairing.
  biMap.set('c', 1);
  assert.strictEqual(biMap.has('a'), false);
  assert.strictEqual(biMap.getKey(1), 'c');
  assert.strictEqual(biMap.size, 2);
  // Setting a key to a new value removes its old value.
  biMap.set('b', 3);
  assert.strictEqual(biMap.hasValue(2), false);
  assert.strictEqual(biMap.getKey(3), 'b');
  // Both at once.
  biMap.set('b', 1);
  assert.deepStrictEqual([...biMap], [['b', 1]]);
  assert.strictEqual(biMap.hasValue(3), false);
  // Setting the same pair again keeps its position.
  biMap.set('d', 4).set('b', 1);
  assert.deepStrictEqual([...biMap], [['b', 1], ['d', 4]]);
  // The value undefined is a value like any other.
  biMap.set('u', undefined);
  assert.strictEqual(biMap.getKey(undefined), 'u');
  biMap.set('v', undefined);
  assert.strictEqual(biMap.has('u'), false);
  assert.strictEqual(biMap.delete('v'), true);
  assert.strictEqual(biMap.hasValue(undefined), false);
  assert.strictEqual(biMap.delete('v'), false);
  assert.strictEqual(biMap.deleteValue(4), true);
  assert.strictEqual(biMap.has('d'), false);
  assert.strictEqual(biMap.deleteValue(4), false);
  biMap.set(undefined, 'x');
  assert.strictEqual(biMap.deleteValue('x'), true);
  assert.strictEqual(biMap.has(undefined), false);
  biMap.clear();
  assert.strictEqual(biMap.size, 0);
  assert.strictEqual(biMap.hasValue(1), false);

  // SameValueZero on both sides.
  biMap.set(NaN, -0);
  assert.strictEqual(biMap.getKey(0), NaN);
  assert.strictEqual(biMap.get(NaN), -0);
  biMap.set(1, 0);
  assert.strictEqual(biMap.has(NaN), false);
}

{
  // The BiMap returned by inverse() is a view.
  const biMap = BiMap.from([['a', 1], ['b', 2]]);
  const inverse = biMap.inverse();
  assert.ok(inverse instanceof BiMap);
  assert.strictEqual(inverse.inverse(), biMap);
  assert.strictEqual(biMap.inverse(), inverse);
  assert.strictEqual(inverse.get(1), 'a');
  assert.strictEqual(inverse.getKey('b'), 2);
  inverse.set(3, 'c');
  assert.strictEqual(biMap.get('c'), 3);
  biMap.delete('a');
  assert.strictEqual(inverse.has(1), false);
  assert.strictEqual(inverse.size, 2);
  assert.deepStrictEqual([...inverse], [[2, 'b'], [3, 'c']]);
  assert.strictEqual(inspect(inverse), "BiMap(2) { 2 => 'b', 3 => 'c' }");
}

{
  // Iteration follows Map iterators, forEach() and inspect().
  const biMap = BiMap.from([['a', 1], ['b', 2], ['c', 3]]);
  assert.strictEqual(biMap[Symbol.iterator], biMap.entries);
  assert.deepStrictEqual([...biMap.keys()], ['a', 'b', 'c']);
  assert.deepStrictEqual([...biMap.values()], [1, 2, 3]);
  const iterator = biMap.keys();
  assert.strictEqual(Object.prototype.toString.call(iterator),
                     '[object BiMap Iterator]');
  assert.strictEqual(iterator.next().value, 'a');
  biMap.delete('b');
  biMap.set('d', 4);
  assert.deepStrictEqual(iterator.toArray(), ['c', 'd']);
  biMap.set('e', 5);
  assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });
  const calls = [];
  biMap.forEach(function(value, key, target) {
    assert.strictEqual(this, 1);
    assert.strictEqual(target, biMap);
    calls.push([key, value]);
  }, 1);
  assert.deepStrictEqual(calls, [...biMap]);
  assert.throws(() => biMap.forEach(), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.strictEqual(inspect(BiMap.from([['a', 1]])), "BiMap(1) { 'a' => 1 }");
}

{
  // A randomized test: forward and reverse lookups stay consistent.
  const biMap = new BiMap();
  const model = new Map();
  for (let i = 0; i < 3000; i++) {
    const key = random(20);
    const value = random(20);
    switch (random(4)) {
      case 0:
      case 1:
        biMap.set(key, value);
        for (const [k, v] of model) if (v === value) model.delete(k);
        model.set(key, value);
        break;
      case 2:
        assert.strictEqual(biMap.delete(key), model.delete(key));
        break;
      default: {
        let found = false;
        for (const [k, v] of model) {
          if (v === value) {
            model.delete(k);
            found = true;
          }
        }
        assert.strictEqual(biMap.deleteValue(value), found);
      }
    }
    assert.strictEqual(biMap.size, model.size);
  }
  assert.deepStrictEqual(new Map(biMap), model);
  for (const [key, value] of model) assert.strictEqual(biMap.getKey(value), key);
}

// Counter

{
  const counter = new Counter();
  assert.strictEqual(counter.size, 0);
  assert.strictEqual(counter.total, 0);
  assert.strictEqual(Object.prototype.toString.call(counter),
                     '[object Counter]');
  assert.strictEqual(counter.add('a'), 1);
  assert.strictEqual(counter.add('a'), 2);
  assert.strictEqual(counter.add('b', 5), 5);
  assert.strictEqual(counter.add('c', 0), 0);
  assert.strictEqual(counter.has('c'), false);
  assert.strictEqual(counter.add('a', 0), 2);
  assert.strictEqual(counter.count('a'), 2);
  assert.strictEqual(counter.count('z'), 0);
  assert.strictEqual(counter.size, 2);
  assert.strictEqual(counter.total, 7);
  assert.strictEqual(counter.delete('b', 2), true);
  assert.strictEqual(counter.count('b'), 3);
  assert.strictEqual(counter.total, 5);
  assert.strictEqual(counter.delete('b', 10), true);
  assert.strictEqual(counter.has('b'), false);
  assert.strictEqual(counter.total, 2);
  assert.strictEqual(counter.delete('b'), false);
  assert.strictEqual(counter.delete('a'), true);
  assert.strictEqual(counter.total, 0);
  assert.strictEqual(counter.size, 0);
  counter.add('x', 3);
  counter.clear();
  assert.strictEqual(counter.total, 0);
  assert.strictEqual(counter.size, 0);

  for (const count of [-1, 1.5, '1', null, NaN]) {
    assert.throws(() => counter.add('a', count), {
      code: typeof count === 'number' ? 'ERR_OUT_OF_RANGE' :
        'ERR_INVALID_ARG_TYPE',
    });
    assert.throws(() => counter.delete('a', count), {
      code: typeof count === 'number' ? 'ERR_OUT_OF_RANGE' :
        'ERR_INVALID_ARG_TYPE',
    });
  }
  assert.strictEqual(counter.size, 0);
}

{
  // mostCommon()
  const counter = Counter.from('abracadabra');
  assert.strictEqual(counter.total, 11);
  assert.deepStrictEqual(counter.mostCommon(),
                         [['a', 5], ['b', 2], ['r', 2], ['c', 1], ['d', 1]]);
  assert.deepStrictEqual(counter.mostCommon(2), [['a', 5], ['b', 2]]);
  assert.deepStrictEqual(counter.mostCommon(3),
                         [['a', 5], ['b', 2], ['r', 2]]);
  assert.deepStrictEqual(counter.mostCommon(4),
                         [['a', 5], ['b', 2], ['r', 2], ['c', 1]]);
  assert.deepStrictEqual(counter.mostCommon(0), []);
  assert.deepStrictEqual(counter.mostCommon(100), counter.mostCommon());
  assert.deepStrictEqual(new Counter().mostCommon(), []);
  for (const n of [-1, 1.5, '1', null]) {
    assert.throws(() => counter.mostCommon(n), {
      code: typeof n === 'number' ? 'ERR_OUT_OF_RANGE' : 'ERR_INVALID_ARG_TYPE',
    });
  }

  // Against sorting, with many ties.
  for (let round = 0; round < 30; round++) {
    const random_counter = new Counter();
    const keys = 1 + random(60);
    for (let i = 0; i < 200; i++) random_counter.add(random(keys), 1 + random(3));
    const all = [...random_counter].sort((a, b) => b[1] - a[1]);
    assert.deepStrictEqual(random_counter.mostCommon(), all);
    const n = random(keys + 2);
    assert.deepStrictEqual(random_counter.mostCommon(n), all.slice(0, n));
  }
}

{
  // Iteration follows Map iterators, forEach() and inspect().
  const counter = Counter.from(['x', 'y', 'x']);
  assert.strictEqual(counter[Symbol.iterator], counter.entries);
  assert.deepStrictEqual([...counter], [['x', 2], ['y', 1]]);
  assert.deepStrictEqual([...counter.keys()], ['x', 'y']);
  assert.deepStrictEqual([...counter.values()], [2, 1]);
  const iterator = counter.keys();
  assert.strictEqual(Object.prototype.toString.call(iterator),
                     '[object Counter Iterator]');
  assert.strictEqual(iterator.next().value, 'x');
  counter.delete('y');
  counter.add('z');
  assert.deepStrictEqual(iterator.toArray(), ['z']);
  const calls = [];
  counter.forEach(function(count, key, target) {
    assert.strictEqual(this, 2);
    assert.strictEqual(target, counter);
    calls.push([key, count]);
  }, 2);
  assert.deepStrictEqual(calls, [['x', 2], ['z', 1]]);
  assert.throws(() => counter.forEach(), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.strictEqual(inspect(counter), "Counter(2) { 'x' => 2, 'z' => 1 }");
  assert.strictEqual(inspect({ a: { b: counter } }, { depth: 1 }),
                     '{ a: { b: [Counter] } }');
}

{
  // As in a Map, a key of -0 is stored as 0.
  const multiMap = new MultiMap().add(-0, -0);
  assert.deepStrictEqual([...multiMap.keys()], [0]);
  assert.deepStrictEqual([...multiMap], [[0, -0]]);
  const biMap = new BiMap().set(-0, 'a');
  assert.strictEqual(biMap.getKey('a'), 0);
  assert.deepStrictEqual([...biMap], [[0, 'a']]);
  assert.deepStrictEqual([...biMap.inverse()], [['a', 0]]);
  biMap.inverse().set('b', -0);
  biMap.inverse().set(-0, 'c');
  assert.strictEqual(biMap.get('c'), 0);
}

{
  // mostCommon() orders equal counts by insertion, for few and for many keys.
  for (const size of [1, 10, 63, 64, 65, 1000]) {
    const counter = new Counter();
    const model = [];
    for (let i = 0; i < size; i++) {
      const count = 1 + random(10);
      counter.add(`k${i}`, count);
      model.push([`k${i}`, count]);
    }
    model.sort((a, b) => b[1] - a[1]);
    assert.deepStrictEqual(counter.mostCommon(), model);
    assert.deepStrictEqual(counter.mostCommon(size + 1), model);
    assert.deepStrictEqual(counter.mostCommon(size >> 1),
                           model.slice(0, size >> 1));
  }
}

// KeyIndex

{
  // Each distinct key gets the next integer, and keeps it.
  const ids = new KeyIndex();
  assert.strictEqual(ids.size, 0);
  assert.deepStrictEqual([...ids], []);
  assert.strictEqual(ids.add('us-east'), 0);
  assert.strictEqual(ids.add('eu-west'), 1);
  assert.strictEqual(ids.add('us-east'), 0);
  assert.strictEqual(ids.size, 2);
  assert.strictEqual(ids.keyOf(0), 'us-east');
  assert.strictEqual(ids.keyOf(1), 'eu-west');
  assert.strictEqual(ids.indexOf('us-east'), 0);
  assert.strictEqual(ids.indexOf('eu-west'), 1);
  assert.strictEqual(ids.has('eu-west'), true);

  // Lookups don't add keys.
  assert.strictEqual(ids.indexOf('ap-south'), -1);
  assert.strictEqual(ids.has('ap-south'), false);
  assert.strictEqual(ids.size, 2);

  // Integers without a key, and values that are not integers.
  for (const index of [2, -1, 2 ** 32, Number.MAX_SAFE_INTEGER]) {
    assert.strictEqual(ids.keyOf(index), undefined);
  }
  assert.strictEqual(ids.keyOf(-0), 'us-east');
  for (const index of ['0', undefined, null, 0n, Symbol('s')]) {
    assert.throws(() => ids.keyOf(index), { code: 'ERR_INVALID_ARG_TYPE' });
  }
  for (const index of [0.5, NaN, Infinity]) {
    assert.throws(() => ids.keyOf(index), { code: 'ERR_OUT_OF_RANGE' });
  }
}

{
  // Keys can be any values, and are compared as by Map.
  const object = {};
  const symbol = Symbol('s');
  const keys = [undefined, null, NaN, -0, '0', 0n, false, object, {}, symbol];
  const ids = KeyIndex.from(keys);
  assert.strictEqual(ids.size, keys.length);
  for (let i = 0; i < keys.length; i++) {
    assert.strictEqual(ids.add(keys[i]), i);
    assert.strictEqual(ids.indexOf(keys[i]), i);
    assert.strictEqual(ids.has(keys[i]), true);
    // A key of -0 is stored as 0.
    assert.strictEqual(ids.keyOf(i), i === 3 ? 0 : keys[i]);
  }
  assert.strictEqual(ids.add(0), 3);
  assert.strictEqual(ids.indexOf({}), -1);
  assert.throws(() => KeyIndex.from(5), TypeError);
  assert.throws(() => KeyIndex.from(), TypeError);
}

{
  // Many random keys, compared with an array.
  const ids = new KeyIndex();
  const model = [];
  for (let i = 0; i < 20000; i++) {
    const key = i % 3 === 0 ? random(3000) : `k${random(3000)}`;
    const expected = model.indexOf(key);
    assert.strictEqual(ids.indexOf(key), expected);
    if (expected === -1) model.push(key);
    assert.strictEqual(ids.add(key), expected === -1 ? model.length - 1 : expected);
    assert.strictEqual(ids.size, model.length);
  }
  assert.deepStrictEqual([...ids.keys()], model);
  assert.deepStrictEqual([...ids.values()], [...model.keys()]);
  for (let i = 0; i < model.length; i++) {
    assert.strictEqual(ids.keyOf(i), model[i]);
  }
}

{
  // Iteration is in order of index, and live.
  const ids = KeyIndex.from('abca');
  assert.deepStrictEqual([...ids], [['a', 0], ['b', 1], ['c', 2]]);
  assert.deepStrictEqual([...ids.entries()], [...ids]);
  assert.strictEqual(KeyIndex.prototype[Symbol.iterator],
                     KeyIndex.prototype.entries);
  const iterator = ids.keys();
  assert.strictEqual(Object.prototype.toString.call(iterator),
                     '[object KeyIndex Iterator]');
  const visited = [];
  for (const key of iterator) {
    visited.push(key);
    if (key === 'c') ids.add('d');
  }
  assert.deepStrictEqual(visited, ['a', 'b', 'c', 'd']);
  ids.add('e');
  assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });

  const calls = [];
  const thisArg = {};
  ids.forEach(function(index, key, object) {
    assert.strictEqual(this, thisArg);
    assert.strictEqual(object, ids);
    calls.push([key, index]);
  }, thisArg);
  assert.deepStrictEqual(calls, [...ids]);
  assert.throws(() => ids.forEach(), { code: 'ERR_INVALID_ARG_TYPE' });
}

{
  // KeyIndex inspection.
  const ids = KeyIndex.from(['a', 1]);
  assert.strictEqual(inspect(ids), "KeyIndex(2) { 'a' => 0, 1 => 1 }");
  assert.strictEqual(inspect({ a: { b: ids } }, { depth: 1 }),
                     '{ a: { b: [KeyIndex] } }');
  assert.strictEqual(Object.prototype.toString.call(ids), '[object KeyIndex]');
}
