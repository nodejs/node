// Flags: --experimental-collections
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { inspect } = require('node:util');

common.expectWarning(
  'ExperimentalWarning',
  'node:collections/range is an experimental feature and might change at ' +
  'any time');

const {
  FenwickTree,
  Float64SegmentTree,
  IntervalTree,
  SegmentTree,
} = require('node:collections/range');

assert.throws(() => require('collections/range'),
              { code: 'MODULE_NOT_FOUND' });

// A deterministic pseudo-random number generator, so that failures can be
// reproduced.
function makeRandom(seed) {
  return function random(n) {
    seed = (seed * 1103515245 + 12345) % 2147483648;
    return seed % n;
  };
}

function checkIndexErrors(fn, size) {
  for (const index of [-1, size, 1.5, NaN]) {
    assert.throws(() => fn(index), { code: 'ERR_OUT_OF_RANGE' });
  }
  for (const index of ['0', undefined, null, 0n]) {
    assert.throws(() => fn(index), { code: 'ERR_INVALID_ARG_TYPE' });
  }
}

function checkIndexedIteration(structure, expected) {
  const name = structure.constructor.name;
  assert.deepStrictEqual([...structure], expected);
  assert.deepStrictEqual([...structure.values()], expected);
  assert.deepStrictEqual([...structure.keys()], expected.map((_, i) => i));
  assert.deepStrictEqual([...structure.entries()],
                         expected.map((value, i) => [i, value]));
  assert.deepStrictEqual(structure.toArray(), expected);
  assert.strictEqual(structure[Symbol.iterator], structure.values);
  const iterator = structure.values();
  assert.strictEqual(Object.prototype.toString.call(iterator),
                     '[object Range Iterator]');
  assert.strictEqual(iterator[Symbol.iterator](), iterator);
  assert.deepStrictEqual(structure.keys().map((i) => i * 2).toArray(),
                         expected.map((_, i) => i * 2));
  const calls = [];
  const thisArg = {};
  structure.forEach(function(value, index, target) {
    assert.strictEqual(this, thisArg);
    assert.strictEqual(target, structure);
    calls.push([value, index]);
  }, thisArg);
  assert.deepStrictEqual(calls, expected.map((value, i) => [value, i]));
  assert.throws(() => structure.forEach(), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.strictEqual(Object.prototype.toString.call(structure),
                     `[object ${name}]`);
  assert.strictEqual(inspect({ a: { b: structure } }, { depth: 1 }),
                     `{ a: { b: [${name}] } }`);
}

// FenwickTree

{
  const empty = new FenwickTree(0);
  assert.strictEqual(empty.size, 0);
  assert.strictEqual(empty.prefixSum(0), 0);
  assert.strictEqual(empty.sum(0, 0), 0);
  assert.strictEqual(empty.lowerBound(1), 0);
  assert.strictEqual(empty.upperBound(0), 0);
  assert.deepStrictEqual([...empty], []);

  const tree = new FenwickTree(5);
  assert.deepStrictEqual(tree.toArray(), [0, 0, 0, 0, 0]);
  tree.add(1, 2);
  tree.add(1, 3);
  tree.set(3, 4);
  assert.strictEqual(tree.get(1), 5);
  assert.strictEqual(tree.get(3), 4);
  assert.strictEqual(tree.prefixSum(5), 9);
  assert.strictEqual(tree.prefixSum(2), 5);
  assert.strictEqual(tree.sum(2, 4), 4);
  assert.strictEqual(tree.sum(2, 2), 0);
  checkIndexedIteration(tree, [0, 5, 0, 4, 0]);
  assert.strictEqual(inspect(tree), 'FenwickTree(5) [ 0, 5, 0, 4, 0 ]');
  const copy = tree.toFloat64Array();
  assert.ok(copy instanceof Float64Array);
  assert.deepStrictEqual([...copy], [0, 5, 0, 4, 0]);
  copy[0] = 100;
  assert.strictEqual(tree.get(0), 0);

  // Validation.
  for (const size of [-1, 1.5, 2 ** 30 + 1]) {
    assert.throws(() => new FenwickTree(size), { code: 'ERR_OUT_OF_RANGE' });
  }
  assert.throws(() => new FenwickTree('1'), { code: 'ERR_INVALID_ARG_TYPE' });
  checkIndexErrors((i) => tree.get(i), 5);
  checkIndexErrors((i) => tree.add(i, 1), 5);
  checkIndexErrors((i) => tree.set(i, 1), 5);
  for (const value of ['1', undefined, 1n]) {
    assert.throws(() => tree.add(0, value), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => tree.set(0, value), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => FenwickTree.from([value]),
                  { code: 'ERR_INVALID_ARG_TYPE' });
  }
  for (const value of [NaN, Infinity, -Infinity]) {
    assert.throws(() => tree.add(0, value), { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => tree.set(0, value), { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => FenwickTree.from([value]),
                  { code: 'ERR_OUT_OF_RANGE' });
  }
  // A result that is not finite is rejected and leaves the tree unchanged.
  const large = FenwickTree.from([Number.MAX_VALUE, 1]);
  assert.throws(() => large.add(0, Number.MAX_VALUE),
                { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => large.set(0, -Number.MAX_VALUE),
                { code: 'ERR_OUT_OF_RANGE' });
  assert.deepStrictEqual(large.toArray(), [Number.MAX_VALUE, 1]);
  assert.throws(() => tree.prefixSum(6), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => tree.prefixSum(-1), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => tree.sum(3, 2), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => tree.sum(0, 6), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => tree.sum('0', 1), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => tree.lowerBound(NaN), { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => tree.upperBound('1'), { code: 'ERR_INVALID_ARG_TYPE' });
}

{
  // lowerBound() and upperBound(), including zero weights.
  const tree = FenwickTree.from([0, 2, 0, 3, 1]);
  // Prefix sums of index + 1: 0, 2, 2, 5, 6.
  assert.strictEqual(tree.lowerBound(-1), 0);
  assert.strictEqual(tree.lowerBound(0), 0);
  assert.strictEqual(tree.upperBound(0), 1);
  assert.strictEqual(tree.lowerBound(2), 1);
  assert.strictEqual(tree.upperBound(2), 3);
  assert.strictEqual(tree.lowerBound(2.5), 3);
  assert.strictEqual(tree.lowerBound(6), 4);
  assert.strictEqual(tree.upperBound(6), 5);
  assert.strictEqual(tree.lowerBound(Infinity), 5);
  assert.strictEqual(tree.lowerBound(-Infinity), 0);
  // Weighted sampling never picks an item of weight 0.
  for (let target = 0; target < 6; target += 0.25) {
    assert.notStrictEqual(tree.get(tree.upperBound(target)), 0);
  }

  // With a negative value, the prefix sums are not sorted, and the result is
  // still the smallest index.
  const negative = FenwickTree.from([3, -2, 4]);
  // Prefix sums: 3, 1, 5.
  assert.strictEqual(negative.lowerBound(2), 0);
  assert.strictEqual(negative.lowerBound(4), 2);
  assert.strictEqual(negative.upperBound(3), 2);
  negative.set(1, 2);
  // Prefix sums: 3, 5, 7.
  assert.strictEqual(negative.lowerBound(4), 1);
  negative.add(1, -5);
  assert.strictEqual(negative.lowerBound(4), 2);
}

{
  // Randomized test against an array.
  const random = makeRandom(1);
  for (const size of [1, 2, 3, 7, 8, 9, 31, 100]) {
    const model = Array.from({ length: size }, () => random(10));
    const tree = FenwickTree.from(model);
    for (let step = 0; step < 500; step++) {
      const index = random(size);
      const op = random(6);
      if (op === 0) {
        const delta = random(10) - (step % 3 === 0 ? 5 : 0);
        model[index] += delta;
        tree.add(index, delta);
      } else if (op === 1) {
        model[index] = random(20) - (step % 4 === 0 ? 3 : 0);
        tree.set(index, model[index]);
      } else if (op === 2) {
        const end = random(size + 1);
        const start = random(end + 1);
        let sum = 0;
        for (let i = start; i < end; i++) sum += model[i];
        assert.strictEqual(tree.sum(start, end), sum);
        assert.strictEqual(tree.prefixSum(end) - tree.prefixSum(start), sum);
      } else if (op === 3) {
        assert.strictEqual(tree.get(index), model[index]);
      } else {
        const target = random(60) - 5;
        let lower = size;
        let upper = size;
        let sum = 0;
        for (let i = 0; i < size; i++) {
          sum += model[i];
          if (lower === size && sum >= target) lower = i;
          if (upper === size && sum > target) upper = i;
        }
        assert.strictEqual(tree.lowerBound(target), lower);
        assert.strictEqual(tree.upperBound(target), upper);
      }
    }
    assert.deepStrictEqual(tree.toArray(), model);
    // from() builds the same tree as adding the values one by one.
    const added = new FenwickTree(size);
    model.forEach((value, i) => added.add(i, value));
    for (let end = 0; end <= size; end++) {
      assert.strictEqual(added.prefixSum(end), tree.prefixSum(end));
    }
  }
}

{
  // Iterators read each value when they reach it.
  const tree = FenwickTree.from([1, 2, 3]);
  const iterator = tree.values();
  assert.strictEqual(iterator.next().value, 1);
  tree.set(0, 10);
  tree.set(1, 20);
  assert.deepStrictEqual([...iterator], [20, 3]);
  assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });
  const visited = [];
  tree.forEach((value, index) => {
    visited.push(value);
    if (index === 0) tree.set(2, 30);
  });
  assert.deepStrictEqual(visited, [10, 20, 30]);
}

// SegmentTree

{
  const concat = { combine: (a, b) => a + b, identity: '' };
  const empty = new SegmentTree({ size: 0, ...concat });
  assert.strictEqual(empty.size, 0);
  assert.strictEqual(empty.query(0, 0), '');
  assert.deepStrictEqual([...SegmentTree.from([], concat)], []);

  const tree = new SegmentTree({ size: 3, ...concat });
  assert.deepStrictEqual(tree.toArray(), ['', '', '']);
  tree.set(0, 'a');
  tree.set(2, 'c');
  assert.strictEqual(tree.query(0, 3), 'ac');
  tree.set(1, 'b');
  assert.strictEqual(tree.get(1), 'b');
  assert.strictEqual(tree.query(1, 3), 'bc');
  assert.strictEqual(tree.query(1, 1), '');
  checkIndexedIteration(tree, ['a', 'b', 'c']);
  assert.strictEqual(inspect(tree), "SegmentTree(3) [ 'a', 'b', 'c' ]");

  // combine() is called without a this value, and is not called for an
  // empty range.
  let calls = 0;
  const counted = SegmentTree.from([1, 2, 3], {
    combine: common.mustCallAtLeast(function(a, b) {
      assert.strictEqual(this, undefined);
      calls++;
      return a + b;
    }),
    identity: 0,
  });
  calls = 0;
  assert.strictEqual(counted.query(2, 2), 0);
  assert.strictEqual(calls, 0);
  assert.strictEqual(counted.query(0, 3), 6);

  // Validation.
  assert.throws(() => new SegmentTree(), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new SegmentTree({ size: 1 }),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new SegmentTree({ size: -1, ...concat }),
                { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => SegmentTree.from([]), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => SegmentTree.from([], { identity: 0 }),
                { code: 'ERR_INVALID_ARG_TYPE' });
  checkIndexErrors((i) => tree.get(i), 3);
  checkIndexErrors((i) => tree.set(i, 'x'), 3);
  assert.throws(() => tree.query(2, 1), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => tree.query(0, 4), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => tree.query(0.5, 1), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => tree.query(0, '1'), { code: 'ERR_INVALID_ARG_TYPE' });
}

{
  // Randomized test with a combine function that is not commutative, so that
  // the order of the values is checked, at sizes that are and are not powers
  // of two.
  const random = makeRandom(2);
  const letters = 'abcdefghijklmnopqrstuvwxyz';
  for (let size = 1; size <= 40; size++) {
    const model = Array.from({ length: size }, () => letters[random(26)]);
    const tree = SegmentTree.from(model, {
      combine: (a, b) => a + b,
      identity: '',
    });
    const built = new SegmentTree({
      size,
      combine: (a, b) => a + b,
      identity: '',
    });
    model.forEach((value, i) => built.set(i, value));
    for (let step = 0; step < 200; step++) {
      if (random(3) === 0) {
        const index = random(size);
        model[index] = letters[random(26)];
        tree.set(index, model[index]);
        built.set(index, model[index]);
      } else {
        const end = random(size + 1);
        const start = random(end + 1);
        const expected = model.slice(start, end).join('');
        assert.strictEqual(tree.query(start, end), expected);
        assert.strictEqual(built.query(start, end), expected);
      }
    }
  }
}

// Float64SegmentTree

{
  for (const [operation, identity] of [['sum', 0], ['min', Infinity],
                                       ['max', -Infinity]]) {
    const tree = new Float64SegmentTree({ size: 3, operation });
    assert.strictEqual(tree.operation, operation);
    assert.strictEqual(tree.size, 3);
    assert.deepStrictEqual(tree.toArray(), [identity, identity, identity]);
    assert.strictEqual(tree.query(0, 3), identity);
    assert.strictEqual(tree.query(1, 1), identity);
    tree.set(0, 5);
    tree.set(1, -2);
    tree.set(2, 7);
    checkIndexedIteration(tree, [5, -2, 7]);
    assert.strictEqual(inspect(tree), 'Float64SegmentTree(3) [ 5, -2, 7 ]');
    const expected = { sum: 10, min: -2, max: 7 }[operation];
    assert.strictEqual(tree.query(0, 3), expected);
    const copy = tree.toFloat64Array();
    assert.ok(copy instanceof Float64Array);
    assert.deepStrictEqual([...copy], [5, -2, 7]);
    // Infinities are allowed, NaN is not.
    tree.set(1, Infinity);
    tree.set(1, -Infinity);
    assert.throws(() => tree.set(0, NaN), { code: 'ERR_INVALID_ARG_VALUE' });
    assert.throws(() => tree.set(0, '1'), { code: 'ERR_INVALID_ARG_TYPE' });
    checkIndexErrors((i) => tree.get(i), 3);
    checkIndexErrors((i) => tree.set(i, 0), 3);
    assert.throws(() => tree.query(2, 1), { code: 'ERR_OUT_OF_RANGE' });
  }
  assert.strictEqual(new Float64SegmentTree({ size: 1 }).operation, 'sum');
  assert.strictEqual(Float64SegmentTree.from([1, 2]).operation, 'sum');
  assert.throws(() => new Float64SegmentTree({ size: 1, operation: 'avg' }),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => new Float64SegmentTree(), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => Float64SegmentTree.from([NaN]),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => Float64SegmentTree.from([1], null),
                { code: 'ERR_INVALID_ARG_TYPE' });
}

{
  // Randomized test against an array.
  const random = makeRandom(3);
  const reduce = {
    sum: (array) => array.reduce((a, b) => a + b, 0),
    min: (array) => Math.min(...array),
    max: (array) => Math.max(...array),
  };
  for (const operation of ['sum', 'min', 'max']) {
    for (let size = 1; size <= 33; size++) {
      const model = Array.from({ length: size }, () => random(100) - 50);
      const tree = Float64SegmentTree.from(model, { operation });
      for (let step = 0; step < 200; step++) {
        if (random(3) === 0) {
          const index = random(size);
          model[index] = random(100) - 50;
          tree.set(index, model[index]);
        } else {
          const end = random(size + 1);
          const start = random(end + 1);
          assert.strictEqual(tree.query(start, end),
                             reduce[operation](model.slice(start, end)));
        }
      }
      assert.deepStrictEqual(tree.toArray(), model);
    }
  }
}

// IntervalTree

{
  const tree = new IntervalTree();
  assert.strictEqual(tree.size, 0);
  assert.strictEqual(tree.bounds, 'closed');
  assert.deepStrictEqual([...tree], []);
  assert.deepStrictEqual([...tree.overlapping(0, 1)], []);
  assert.deepStrictEqual([...tree.containing(0)], []);
  assert.strictEqual(tree.delete(0, 1), false);

  assert.strictEqual(tree.add(5, 10, 'a'), tree);
  tree.add(1, 3, 'b').add(5, 10, 'c').add(5, 7, 'd').add(12, 12, 'e');
  tree.add(-Infinity, 0, 'f').add(20, Infinity, 'g');
  assert.strictEqual(tree.size, 7);
  // Ordered by low, then high, then the order of add().
  const all = [
    [-Infinity, 0, 'f'], [1, 3, 'b'], [5, 7, 'd'], [5, 10, 'a'],
    [5, 10, 'c'], [12, 12, 'e'], [20, Infinity, 'g'],
  ];
  assert.deepStrictEqual([...tree], all);
  assert.deepStrictEqual([...tree.entries()], all);
  assert.deepStrictEqual(tree.toArray(), all);
  assert.deepStrictEqual([...tree.keys()], all.map(([l, h]) => [l, h]));
  assert.deepStrictEqual([...tree.values()], all.map((e) => e[2]));
  assert.strictEqual(tree[Symbol.iterator], tree.entries);
  const calls = [];
  const thisArg = {};
  tree.forEach(function(value, low, high, target) {
    assert.strictEqual(this, thisArg);
    assert.strictEqual(target, tree);
    calls.push([low, high, value]);
  }, thisArg);
  assert.deepStrictEqual(calls, all);
  assert.throws(() => tree.forEach(), { code: 'ERR_INVALID_ARG_TYPE' });

  // Closed intervals: touching endpoints overlap.
  assert.deepStrictEqual([...tree.overlapping(3, 5)],
                         [[1, 3, 'b'], [5, 7, 'd'], [5, 10, 'a'],
                          [5, 10, 'c']]);
  assert.deepStrictEqual([...tree.overlapping(10, 12)],
                         [[5, 10, 'a'], [5, 10, 'c'], [12, 12, 'e']]);
  assert.deepStrictEqual([...tree.overlapping(13, 19)], []);
  assert.deepStrictEqual([...tree.containing(0)], [[-Infinity, 0, 'f']]);
  assert.deepStrictEqual([...tree.containing(12)], [[12, 12, 'e']]);
  assert.deepStrictEqual([...tree.containing(1e300)],
                         [[20, Infinity, 'g']]);
  assert.deepStrictEqual([...tree.overlapping(-Infinity, Infinity)], all);

  // has() and delete() compare values with SameValueZero, and delete() removes
  // the first match only.
  assert.strictEqual(tree.has(5, 10, 'c'), true);
  assert.strictEqual(tree.has(5, 10, 'x'), false);
  assert.strictEqual(tree.has(5, 11, 'a'), false);
  tree.add(5, 10, 'a');
  assert.strictEqual(tree.delete(5, 10, 'a'), true);
  assert.deepStrictEqual([...tree.values()], ['f', 'b', 'd', 'c', 'a', 'e', 'g']);
  assert.strictEqual(tree.delete(5, 10, 'b'), false);
  tree.add(2, 2, NaN).add(2, 2, -0).add(2, 2);
  assert.strictEqual(tree.has(2, 2, NaN), true);
  assert.strictEqual(tree.has(2, 2, undefined), true);
  assert.strictEqual(tree.delete(2, 2, 0), true);
  assert.strictEqual(tree.delete(2, 2, NaN), true);
  assert.strictEqual(tree.delete(2, 2), true);
  assert.strictEqual(tree.has(2, 2), false);
  assert.strictEqual(tree.size, 7);

  const iterator = tree.values();
  assert.strictEqual(Object.prototype.toString.call(iterator),
                     '[object IntervalTree Iterator]');
  assert.strictEqual(iterator[Symbol.iterator](), iterator);
  assert.deepStrictEqual(tree.containing(6).map(([, , v]) => v).toArray(),
                         ['d', 'c', 'a']);
  assert.strictEqual(Object.prototype.toString.call(tree),
                     '[object IntervalTree]');
  assert.strictEqual(inspect(IntervalTree.from([[1, 2, 'x']])),
                     "IntervalTree(1) [ [ 1, 2, 'x' ] ]");
  assert.strictEqual(inspect({ a: { b: tree } }, { depth: 1 }),
                     '{ a: { b: [IntervalTree] } }');

  tree.clear();
  assert.strictEqual(tree.size, 0);
  assert.deepStrictEqual([...tree], []);
  tree.add(1, 2, 'z');
  assert.deepStrictEqual([...tree], [[1, 2, 'z']]);

  // Validation.
  for (const [low, high] of [['1', 2], [1, '2'], [1n, 2], [undefined, 1]]) {
    assert.throws(() => tree.add(low, high), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => tree.overlapping(low, high),
                  { code: 'ERR_INVALID_ARG_TYPE' });
  }
  assert.throws(() => tree.add(NaN, 1), { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => tree.add(1, NaN), { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => tree.add(2, 1), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => tree.delete(2, 1), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => tree.has(2, 1), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => tree.overlapping(2, 1), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => tree.containing(NaN), { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => tree.containing('1'), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new IntervalTree(null), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new IntervalTree({ bounds: 'open' }),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => IntervalTree.from([1]), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.strictEqual(tree.size, 1);
}

{
  // Half-open intervals: touching endpoints do not overlap, and empty
  // intervals match nothing.
  const tree = IntervalTree.from([[1, 3, 'a'], [3, 5, 'b'], [4, 4, 'c']],
                                 { bounds: 'half-open' });
  assert.strictEqual(tree.bounds, 'half-open');
  assert.deepStrictEqual([...tree.containing(3)], [[3, 5, 'b']]);
  assert.deepStrictEqual([...tree.containing(1)], [[1, 3, 'a']]);
  assert.deepStrictEqual([...tree.containing(5)], []);
  assert.deepStrictEqual([...tree.containing(4)], [[3, 5, 'b']]);
  assert.deepStrictEqual([...tree.overlapping(0, 1)], []);
  assert.deepStrictEqual([...tree.overlapping(0, 1.5)], [[1, 3, 'a']]);
  assert.deepStrictEqual([...tree.overlapping(3, 4.5)], [[3, 5, 'b']]);
  assert.deepStrictEqual([...tree.overlapping(2, 2)], []);
  assert.deepStrictEqual([...tree], [[1, 3, 'a'], [3, 5, 'b'], [4, 4, 'c']]);
  assert.strictEqual(tree.delete(4, 4, 'c'), true);
}

{
  // Randomized test against an array, for both kinds of bounds. Uses small
  // integer bounds so that there are many duplicates and touching endpoints.
  const random = makeRandom(4);
  for (const bounds of ['closed', 'half-open']) {
    const halfOpen = bounds === 'half-open';
    const overlaps = ([low, high], qLow, qHigh) => (halfOpen ?
      low < qHigh && qLow < high && low < high && qLow < qHigh :
      low <= qHigh && qLow <= high);
    const contains = ([low, high], point) => (halfOpen ?
      low <= point && point < high : low <= point && point <= high);
    const sorted = (array) => array.slice().sort(
      (a, b) => a[0] - b[0] || a[1] - b[1] || a[3] - b[3]);
    const tree = new IntervalTree({ bounds });
    let model = [];
    let sequence = 0;
    for (let step = 0; step < 4000; step++) {
      const op = random(10);
      if (op < 4 || model.length < 5) {
        const low = random(50);
        const high = low + random(8);
        const value = random(4);
        tree.add(low, high, value);
        model.push([low, high, value, sequence++]);
      } else if (op < 6) {
        let low;
        let high;
        let value;
        if (random(4) === 0) {
          low = random(50);
          high = low + random(8);
          value = random(4);
        } else {
          [low, high, value] = model[random(model.length)];
        }
        const first = sorted(model).find(
          (e) => e[0] === low && e[1] === high && e[2] === value);
        assert.strictEqual(tree.has(low, high, value), first !== undefined);
        assert.strictEqual(tree.delete(low, high, value), first !== undefined);
        if (first !== undefined) model = model.filter((e) => e !== first);
      } else if (op < 8) {
        const low = random(60) - 5;
        const high = low + random(10);
        const expected = sorted(model)
          .filter((e) => overlaps(e, low, high))
          .map(([l, h, v]) => [l, h, v]);
        assert.deepStrictEqual([...tree.overlapping(low, high)], expected);
      } else if (op < 9) {
        const point = random(60) - 5;
        const expected = sorted(model)
          .filter((e) => contains(e, point))
          .map(([l, h, v]) => [l, h, v]);
        assert.deepStrictEqual([...tree.containing(point)], expected);
      } else {
        assert.strictEqual(tree.size, model.length);
        assert.deepStrictEqual(tree.toArray(),
                               sorted(model).map(([l, h, v]) => [l, h, v]));
      }
      if (step === 2000) {
        tree.clear();
        model = [];
      }
    }
  }
}

{
  // Iterators are live: intervals added after the iterator's position are
  // visited, intervals removed before they are reached are not, and an
  // iterator that is done stays done.
  const tree = IntervalTree.from([[1, 1, 'a'], [2, 2, 'b'], [3, 3, 'c'],
                                  [4, 4, 'd']]);
  const iterator = tree.values();
  // Intervals added before the first call to next() are visited.
  tree.add(0, 0, 'start');
  assert.strictEqual(iterator.next().value, 'start');
  assert.strictEqual(iterator.next().value, 'a');
  tree.add(0, 5, 'before');
  tree.add(2, 2, 'b2');
  tree.delete(3, 3, 'c');
  assert.strictEqual(iterator.next().value, 'b');
  // An equal interval added later sorts after the earlier one.
  assert.strictEqual(iterator.next().value, 'b2');
  tree.add(5, 5, 'e');
  assert.deepStrictEqual([...iterator], ['d', 'e']);
  tree.add(6, 6, 'f');
  assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });

  // Removing the interval that was returned last does not lose the place.
  const query = tree.overlapping(1, 4);
  assert.deepStrictEqual(query.next().value, [0, 5, 'before']);
  assert.deepStrictEqual(query.next().value, [1, 1, 'a']);
  tree.delete(1, 1, 'a');
  tree.delete(0, 5, 'before');
  assert.deepStrictEqual([...query].map((e) => e[2]), ['b', 'b2', 'd']);

  // Deleting while looping, including nodes with two children.
  const big = new IntervalTree();
  for (let i = 0; i < 100; i++) big.add(i, i + 2, i);
  const visited = [];
  for (const [low, high, value] of big) {
    visited.push(value);
    if (value % 2 === 0) big.delete(low + 1, high + 1, value + 1);
    if (value === 50) big.add(1000, 1000, 1000);
    if (value === 60) big.add(10, 10, -1);
  }
  const expected = [];
  for (let i = 0; i < 100; i += 2) expected.push(i);
  expected.push(1000);
  assert.deepStrictEqual(visited, expected);
  assert.strictEqual(big.size, 52);

  const each = IntervalTree.from([[1, 1, 1], [2, 2, 2], [3, 3, 3]]);
  const forEachVisited = [];
  each.forEach((value) => {
    forEachVisited.push(value);
    if (value === 1) each.delete(2, 2, 2);
    if (value === 3) each.add(4, 4, 4);
  });
  assert.deepStrictEqual(forEachVisited, [1, 3, 4]);

  // clear() ends iterators, but intervals added after it that sort after the
  // iterator's position are visited.
  const cleared = IntervalTree.from([[1, 1, 1], [2, 2, 2]]);
  const clearedIterator = cleared.values();
  clearedIterator.next();
  cleared.clear();
  cleared.add(0, 0, 0);
  cleared.add(9, 9, 9);
  assert.deepStrictEqual([...clearedIterator], [9]);
}

{
  // Many intervals: stays balanced (the scratch stacks hold one path), reuses
  // freed nodes and finds the overlaps.
  const tree = new IntervalTree();
  const n = 20000;
  for (let i = 0; i < n; i++) tree.add(i, i + 10, i);
  for (let i = 0; i < n; i += 2) assert.strictEqual(tree.delete(i, i + 10, i), true);
  for (let i = n; i < n + 1000; i++) tree.add(-i, -i, i);
  assert.strictEqual(tree.size, n / 2 + 1000);
  assert.deepStrictEqual([...tree.containing(15000)].map((e) => e[2]),
                         [14991, 14993, 14995, 14997, 14999]);
  // Descending inserts too.
  const descending = new IntervalTree();
  for (let i = n; i > 0; i--) descending.add(i, i, i);
  assert.deepStrictEqual([...descending.overlapping(5, 7)].map((e) => e[2]),
                         [5, 6, 7]);
}

function assertSameIntervals(actual, expected, n) {
  assert.strictEqual(actual.size, expected.size);
  assert.deepStrictEqual([...actual], [...expected]);
  for (let low = -5; low < n; low += 1 + (n >> 4)) {
    assert.deepStrictEqual([...actual.overlapping(low, low + 4)],
                           [...expected.overlapping(low, low + 4)]);
  }
}

{
  // from() is the same as adding the intervals in turn, whatever their order,
  // and the tree can be changed afterwards.
  const random = makeRandom(99);
  for (const n of [0, 1, 2, 7, 8, 9, 63, 64, 65, 500]) {
    for (const order of ['random', 'sorted', 'equal']) {
      const entries = [];
      for (let i = 0; i < n; i++) {
        const low = order === 'random' ? random(n) - 5 :
          order === 'sorted' ? i : 1;
        entries.push([low, low + (order === 'sorted' ? 3 : random(6)), i]);
      }
      const built = IntervalTree.from(entries);
      const added = new IntervalTree();
      for (const { 0: low, 1: high, 2: value } of entries) {
        added.add(low, high, value);
      }
      assertSameIntervals(built, added, n);
      for (let i = 0; i < n; i++) {
        const entry = entries[random(n)];
        assert.strictEqual(built.delete(...entry), added.delete(...entry));
        const low = random(n);
        built.add(low, low + 2, -i);
        added.add(low, low + 2, -i);
      }
      assertSameIntervals(built, added, n);
    }
  }
  assert.throws(() => IntervalTree.from([[1, 2], [3, 2]]),
                { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => IntervalTree.from([[1, 2], ['3', 4]]),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => IntervalTree.from([[1, 2], null]),
                { code: 'ERR_INVALID_ARG_TYPE' });
}
