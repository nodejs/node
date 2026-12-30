// Flags: --experimental-collections
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { inspect } = require('node:util');

common.expectWarning(
  'ExperimentalWarning',
  'node:collections/bitset is an experimental feature and might change at ' +
  'any time');

const { BitSet } = require('node:collections/bitset');

assert.throws(() => require('collections/bitset'),
              { code: 'MODULE_NOT_FOUND' });

// A deterministic pseudo-random number generator (mulberry32).
function random(seed) {
  return () => {
    seed = (seed + 0x6d2b79f5) | 0;
    let t = Math.imul(seed ^ (seed >>> 15), 1 | seed);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}

function sorted(set) {
  return [...set].sort((a, b) => a - b);
}

{
  // Empty set.
  const set = new BitSet();
  assert.strictEqual(set.size, 0);
  assert.strictEqual(set.has(0), false);
  assert.strictEqual(set.delete(0), false);
  assert.deepStrictEqual([...set], []);
  assert.strictEqual(set.nextSetBit(0), -1);
  assert.strictEqual(set.previousSetBit(100), -1);
  assert.strictEqual(set.nextClearBit(0), 0);
  assert.strictEqual(Object.prototype.toString.call(set), '[object BitSet]');
  assert.strictEqual(new BitSet(1000).size, 0);
}

{
  // add(), delete(), has() and toggle().
  const set = new BitSet();
  assert.strictEqual(set.add(5), set);
  assert.strictEqual(set.add(5), set);
  assert.strictEqual(set.size, 1);
  assert.strictEqual(set.has(5), true);
  assert.strictEqual(set.has(4), false);
  set.add(0).add(31).add(32).add(1000);
  assert.strictEqual(set.size, 5);
  assert.deepStrictEqual([...set], [0, 5, 31, 32, 1000]);
  assert.strictEqual(set.delete(31), true);
  assert.strictEqual(set.delete(31), false);
  assert.strictEqual(set.delete(1e6), false);
  assert.strictEqual(set.toggle(31), true);
  assert.strictEqual(set.toggle(5), false);
  assert.strictEqual(set.toggle(5000), true);
  assert.deepStrictEqual([...set], [0, 31, 32, 1000, 5000]);
  assert.strictEqual(set.size, 5);
  set.clear();
  assert.strictEqual(set.size, 0);
  assert.deepStrictEqual([...set], []);
  assert.strictEqual(set.has(1000), false);

  // The largest member.
  const max = 2 ** 32 - 1;
  const large = new BitSet().add(max);
  assert.strictEqual(large.has(max), true);
  assert.deepStrictEqual([...large], [max]);
  assert.strictEqual(large.previousSetBit(2 ** 40), max);
  assert.strictEqual(large.nextClearBit(max), -1);
  assert.strictEqual(large.nextSetBit(max + 1), -1);
}

{
  // Validation. has() and delete() return false for values that cannot be
  // members, as Set does; add() and toggle() throw.
  const set = BitSet.from([1]);
  for (const value of [-1, 1.5, 2 ** 32, NaN, Infinity, '1', 1n, null,
                       undefined, { valueOf() { return 1; } }]) {
    assert.strictEqual(set.has(value), false);
    assert.strictEqual(set.delete(value), false);
    const code = typeof value === 'number' ?
      'ERR_OUT_OF_RANGE' : 'ERR_INVALID_ARG_TYPE';
    assert.throws(() => set.add(value), { code });
    assert.throws(() => set.toggle(value), { code });
  }
  assert.strictEqual(set.size, 1);
  assert.strictEqual(set.has(-0), false);
  set.add(-0);
  assert.strictEqual(set.has(0), true);
  assert.throws(() => new BitSet(-1), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => new BitSet('1'), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => set.addRange(5, 4), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => set.addRange(0, 2 ** 32 + 1),
                { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => set.deleteRange(-1, 4), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => set.nextSetBit(-1), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => set.nextClearBit('0'), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => set.previousSetBit(-2), { code: 'ERR_OUT_OF_RANGE' });
  for (const method of ['union', 'intersection', 'difference',
                        'symmetricDifference', 'unionWith',
                        'intersectionWith', 'differenceWith',
                        'symmetricDifferenceWith', 'isSubsetOf',
                        'isSupersetOf', 'isDisjointFrom']) {
    for (const other of [new Set([1]), [1], null, undefined, 1]) {
      assert.throws(() => set[method](other), { code: 'ERR_INVALID_ARG_TYPE' });
    }
  }
  assert.throws(() => BitSet.prototype.has.call({}, 1), TypeError);
}

{
  // nextSetBit(), previousSetBit() and nextClearBit().
  const set = BitSet.from([3, 31, 32, 64, 200]);
  assert.strictEqual(set.nextSetBit(0), 3);
  assert.strictEqual(set.nextSetBit(3), 3);
  assert.strictEqual(set.nextSetBit(4), 31);
  assert.strictEqual(set.nextSetBit(33), 64);
  assert.strictEqual(set.nextSetBit(201), -1);
  assert.strictEqual(set.nextSetBit(2 ** 40), -1);
  assert.strictEqual(set.previousSetBit(-1), -1);
  assert.strictEqual(set.previousSetBit(2), -1);
  assert.strictEqual(set.previousSetBit(3), 3);
  assert.strictEqual(set.previousSetBit(63), 32);
  assert.strictEqual(set.previousSetBit(1e6), 200);
  assert.strictEqual(set.nextClearBit(3), 4);
  assert.strictEqual(set.nextClearBit(31), 33);
  assert.strictEqual(set.nextClearBit(1e6), 1e6);
  const full = new BitSet().addRange(0, 96);
  assert.strictEqual(full.nextClearBit(0), 96);
}

{
  // addRange() and deleteRange().
  const set = new BitSet();
  assert.strictEqual(set.addRange(10, 10), set);
  assert.strictEqual(set.size, 0);
  set.addRange(3, 5);
  assert.deepStrictEqual([...set], [3, 4]);
  set.addRange(30, 100);
  assert.strictEqual(set.size, 72);
  set.add(200);
  set.deleteRange(31, 99);
  assert.deepStrictEqual([...set], [3, 4, 30, 99, 200]);
  set.deleteRange(0, 2 ** 32);
  assert.strictEqual(set.size, 0);
  set.addRange(2 ** 32 - 3, 2 ** 32);
  assert.deepStrictEqual([...set], [2 ** 32 - 3, 2 ** 32 - 2, 2 ** 32 - 1]);
}

{
  // A randomized model test against a Set.
  const rand = random(42);
  const set = new BitSet();
  const model = new Set();
  for (let i = 0; i < 20000; i++) {
    const op = rand();
    const index = Math.floor(rand() * (i < 10000 ? 300 : 5000));
    if (op < 0.4) {
      set.add(index);
      model.add(index);
    } else if (op < 0.6) {
      assert.strictEqual(set.delete(index), model.delete(index));
    } else if (op < 0.7) {
      const had = model.has(index);
      if (had) model.delete(index); else model.add(index);
      assert.strictEqual(set.toggle(index), !had);
    } else if (op < 0.72) {
      const end = index + Math.floor(rand() * 100);
      if (rand() < 0.5) {
        set.addRange(index, end);
        for (let j = index; j < end; j++) model.add(j);
      } else {
        set.deleteRange(index, end);
        for (let j = index; j < end; j++) model.delete(j);
      }
    } else {
      assert.strictEqual(set.has(index), model.has(index));
      let next = index;
      while (next < 5100 && !model.has(next)) next++;
      assert.strictEqual(set.nextSetBit(index), next === 5100 ? -1 : next);
      let previous = index;
      while (previous >= 0 && !model.has(previous)) previous--;
      assert.strictEqual(set.previousSetBit(index), previous);
      let clear = index;
      while (model.has(clear)) clear++;
      assert.strictEqual(set.nextClearBit(index), clear);
    }
    assert.strictEqual(set.size, model.size);
  }
  assert.deepStrictEqual([...set], sorted(model));
}

{
  // Set operations against a model, including sets of different lengths.
  const rand = random(7);
  for (let round = 0; round < 50; round++) {
    const aModel = new Set();
    const bModel = new Set();
    const aRange = 1 + Math.floor(rand() * 500);
    const bRange = 1 + Math.floor(rand() * 500);
    for (let i = 0; i < 60; i++) {
      aModel.add(Math.floor(rand() * aRange));
      bModel.add(Math.floor(rand() * bRange));
    }
    const a = BitSet.from(aModel);
    const b = BitSet.from(bModel);
    for (const method of ['union', 'intersection', 'difference',
                          'symmetricDifference']) {
      const expected = sorted(aModel[method](bModel));
      const result = a[method](b);
      assert.ok(result instanceof BitSet);
      assert.notStrictEqual(result, a);
      assert.deepStrictEqual([...result], expected);
      assert.strictEqual(result.size, expected.length);
      const copy = BitSet.from(aModel);
      assert.strictEqual(copy[`${method}With`](b), copy);
      assert.deepStrictEqual([...copy], expected);
      assert.strictEqual(copy.size, expected.length);
      // The operands are unchanged.
      assert.deepStrictEqual([...a], sorted(aModel));
      assert.deepStrictEqual([...b], sorted(bModel));
    }
    for (const method of ['isSubsetOf', 'isSupersetOf', 'isDisjointFrom']) {
      assert.strictEqual(a[method](b), aModel[method](bModel));
      const sub = a.intersection(b);
      assert.strictEqual(sub[method](a), new Set(sub)[method](aModel));
    }
  }
  const a = BitSet.from([1, 2]);
  assert.strictEqual(a.isSubsetOf(a), true);
  assert.strictEqual(new BitSet().isSubsetOf(a), true);
  assert.strictEqual(new BitSet().isDisjointFrom(new BitSet()), true);
  // A set with trailing empty words is still a subset.
  const grown = BitSet.from([1, 5000]);
  grown.delete(5000);
  assert.strictEqual(grown.isSubsetOf(a), true);
  assert.strictEqual(a.isSupersetOf(grown), true);
}

{
  // keys(), values(), entries() and forEach().
  const set = BitSet.from([10, 2, 300]);
  assert.deepStrictEqual([...set.keys()], [2, 10, 300]);
  assert.deepStrictEqual([...set.values()], [2, 10, 300]);
  assert.deepStrictEqual([...set.entries()],
                         [[2, 2], [10, 10], [300, 300]]);
  assert.strictEqual(set[Symbol.iterator], set.values);
  assert.strictEqual(set.keys, set.values);
  for (const key of Reflect.ownKeys(BitSet.prototype)) {
    assert.strictEqual(
      Object.getOwnPropertyDescriptor(BitSet.prototype, key).enumerable,
      false);
  }
  const iterator = set.values();
  assert.strictEqual(Object.prototype.toString.call(iterator),
                     '[object BitSet Iterator]');
  assert.strictEqual(iterator[Symbol.iterator](), iterator);
  assert.deepStrictEqual(set.values().map((x) => x * 2).toArray(),
                         [4, 20, 600]);
  const calls = [];
  const thisArg = {};
  set.forEach(function(value, key, target) {
    assert.strictEqual(this, thisArg);
    assert.strictEqual(target, set);
    calls.push([value, key]);
  }, thisArg);
  assert.deepStrictEqual(calls, [[2, 2], [10, 10], [300, 300]]);
  assert.throws(() => set.forEach(), { code: 'ERR_INVALID_ARG_TYPE' });
}

{
  // Iterators are live: members added ahead of the iterator are visited
  // (including after the set grows), members deleted before it reaches them
  // are not, members added behind it are not, and an iterator that is done
  // stays done.
  const set = BitSet.from([1, 2, 3, 4]);
  const iterator = set.values();
  assert.strictEqual(iterator.next().value, 1);
  set.delete(2);
  set.add(0);
  set.add(10000);
  assert.strictEqual(iterator.next().value, 3);
  set.clear();
  set.add(50);
  assert.deepStrictEqual([...iterator], [50]);
  set.add(60);
  assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });

  const visited = [];
  const each = BitSet.from([1, 2, 3]);
  each.forEach((value) => {
    visited.push(value);
    if (value === 1) each.delete(2);
    if (value < 100) each.add(value * 64);
  });
  assert.deepStrictEqual(visited, [1, 3, 64, 192, 4096]);

  // The top bit of a word, word boundaries, the largest member, and members
  // added ahead in the word being visited.
  const edges = BitSet.from([0, 3, 31, 32, 63, 2 ** 32 - 1]);
  const seen = [];
  edges.forEach((value) => {
    seen.push(value);
    if (value === 3) edges.add(5);
    if (value === 5) edges.add(30);
    if (value === 31) edges.add(1);
  });
  assert.deepStrictEqual(seen, [0, 3, 5, 30, 31, 32, 63, 2 ** 32 - 1]);
  assert.deepStrictEqual([...edges], [0, 1, 3, 5, 30, 31, 32, 63, 2 ** 32 - 1]);
}

{
  // inspect()
  const set = BitSet.from([1, 40]);
  assert.strictEqual(inspect(set), 'BitSet(2) [ 1, 40 ]');
  assert.strictEqual(inspect({ a: { b: set } }, { depth: 1 }),
                     '{ a: { b: [BitSet] } }');
  assert.strictEqual(inspect(new BitSet()), 'BitSet(0) []');
}
