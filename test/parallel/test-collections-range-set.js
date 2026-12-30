// Flags: --experimental-collections --no-warnings
'use strict';

require('../common');
const assert = require('node:assert');
const { inspect } = require('node:util');

const { BigIntRangeSet, RangeSet } = require('node:collections/range');

// A deterministic pseudo-random number generator (mulberry32) that returns
// integers from 0 to n - 1.
function random(seed) {
  return (n) => {
    seed = (seed + 0x6d2b79f5) | 0;
    let t = Math.imul(seed ^ (seed >>> 15), 1 | seed);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) % n;
  };
}

// The [start, end] ranges of the integers for which a function returns true.
function rangesOf(has, start, end) {
  const ranges = [];
  for (let i = start; i < end; i++) {
    if (!has(i)) continue;
    const from = i;
    while (i < end && has(i)) i++;
    ranges.push([from, i]);
  }
  return ranges;
}

// Everything is tested with numbers and with bigints. `v` converts a number, or
// each of an array of ranges, to the type of the set.
for (const [Class, convert] of [[RangeSet, Number], [BigIntRangeSet, BigInt]]) {
  const v = (value) => (Array.isArray(value) ? value.map(v) : convert(value));
  const name = Class.name;
  const from = (ranges) => Class.from(v(ranges));

  {
    // Ranges are joined when they overlap or touch.
    const set = new Class();
    assert.strictEqual(set.size, 0);
    assert.strictEqual(set.count(), v(0));
    assert.strictEqual(set.first(), undefined);
    assert.strictEqual(set.last(), undefined);
    assert.deepStrictEqual([...set], []);
    assert.strictEqual(set.addRange(v(10), v(20)), set);
    set.addRange(v(30), v(40));
    assert.deepStrictEqual([...set], v([[10, 20], [30, 40]]));
    set.addRange(v(20), v(25));
    assert.deepStrictEqual([...set], v([[10, 25], [30, 40]]));
    set.addRange(v(26), v(30));
    assert.deepStrictEqual([...set], v([[10, 25], [26, 40]]));
    assert.strictEqual(set.add(v(25)), set);
    assert.deepStrictEqual([...set], v([[10, 40]]));
    set.addRange(v(5), v(12)).addRange(v(15), v(18)).addRange(v(50), v(50));
    assert.deepStrictEqual([...set], v([[5, 40]]));
    assert.strictEqual(set.size, 1);
    assert.strictEqual(set.count(), v(35));

    // Removing integers splits, shortens and removes ranges.
    assert.strictEqual(set.deleteRange(v(10), v(20)), set);
    assert.deepStrictEqual([...set], v([[5, 10], [20, 40]]));
    assert.strictEqual(set.delete(v(5)), true);
    assert.strictEqual(set.delete(v(5)), false);
    assert.strictEqual(set.delete(v(39)), true);
    assert.strictEqual(set.delete(v(30)), true);
    assert.deepStrictEqual([...set], v([[6, 10], [20, 30], [31, 39]]));
    set.deleteRange(v(25), v(25));
    set.deleteRange(v(9), v(32));
    assert.deepStrictEqual([...set], v([[6, 9], [32, 39]]));
    assert.deepStrictEqual(set.first(), v([6, 9]));
    assert.deepStrictEqual(set.last(), v([32, 39]));
    set.clear();
    assert.strictEqual(set.size, 0);
    assert.deepStrictEqual([...set], []);
    set.add(v(-3)).add(v(-2));
    assert.deepStrictEqual([...set], v([[-3, -1]]));
  }

  {
    // Queries.
    const set = from([[10, 20], [30, 40]]);
    for (const [value, expected] of [[9], [10, [10, 20]], [19, [10, 20]], [20],
                                     [29], [30, [30, 40]], [40]]) {
      assert.strictEqual(set.has(v(value)), expected !== undefined);
      assert.deepStrictEqual(set.rangeOf(v(value)), expected && v(expected));
    }
    assert.strictEqual(set.hasRange(v(10), v(20)), true);
    assert.strictEqual(set.hasRange(v(12), v(15)), true);
    assert.strictEqual(set.hasRange(v(12), v(21)), false);
    assert.strictEqual(set.hasRange(v(9), v(12)), false);
    assert.strictEqual(set.hasRange(v(10), v(40)), false);
    assert.strictEqual(set.hasRange(v(0), v(5)), false);
    assert.strictEqual(set.hasRange(v(25), v(25)), true);
    assert.strictEqual(set.overlaps(v(0), v(10)), false);
    assert.strictEqual(set.overlaps(v(0), v(11)), true);
    assert.strictEqual(set.overlaps(v(20), v(30)), false);
    assert.strictEqual(set.overlaps(v(19), v(30)), true);
    assert.strictEqual(set.overlaps(v(0), v(100)), true);
    assert.strictEqual(set.overlaps(v(40), v(100)), false);
    assert.strictEqual(set.overlaps(v(15), v(15)), false);

    // The ranges and the gaps are clipped, and cover the whole range together.
    assert.deepStrictEqual([...set.ranges(v(15), v(35))],
                           v([[15, 20], [30, 35]]));
    assert.deepStrictEqual([...set.gaps(v(15), v(35))], v([[20, 30]]));
    assert.deepStrictEqual([...set.gaps(v(0), v(50))],
                           v([[0, 10], [20, 30], [40, 50]]));
    assert.deepStrictEqual([...set.ranges(v(20), v(30))], []);
    assert.deepStrictEqual([...set.gaps(v(20), v(30))], v([[20, 30]]));
    assert.deepStrictEqual([...set.gaps(v(10), v(20))], []);
    assert.deepStrictEqual([...set.gaps(v(5), v(5))], []);
    assert.deepStrictEqual([...set.ranges(v(15), v(15))], []);
    assert.deepStrictEqual([...new Class().gaps(v(1), v(3))], v([[1, 3]]));

    // Values that can't be in the set.
    for (const value of [undefined, null, '10', 10.5, NaN, Infinity, {},
                         typeof v(0) === 'bigint' ? 10 : 10n]) {
      assert.strictEqual(set.has(value), false);
      assert.strictEqual(set.delete(value), false);
      assert.strictEqual(set.rangeOf(value), undefined);
    }
  }

  {
    // Iterators are live, and never return an integer twice.
    const set = from([[0, 10], [20, 30], [40, 50]]);
    const iterator = set.values();
    assert.strictEqual(Object.prototype.toString.call(iterator),
                       `[object ${name} Iterator]`);
    assert.deepStrictEqual(iterator.next(), { value: v([0, 10]), done: false });
    set.addRange(v(5), v(15));
    set.deleteRange(v(20), v(30));
    set.addRange(v(-10), v(-5));
    assert.deepStrictEqual(iterator.next(), { value: v([10, 15]), done: false });
    assert.deepStrictEqual(iterator.next(), { value: v([40, 50]), done: false });
    assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });
    set.addRange(v(60), v(70));
    assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });

    // Filling each gap while iterating over the gaps.
    for (const [start, end] of set.gaps(v(-20), v(80))) {
      set.addRange(start, end);
    }
    assert.deepStrictEqual([...set], v([[-20, 80]]));
    // Splitting the range that the iterator is in.
    const ranges = set.ranges(v(0), v(50));
    set.deleteRange(v(10), v(20));
    assert.deepStrictEqual([...ranges], v([[0, 10], [20, 50]]));

    const cleared = from([[1, 2], [3, 4]]);
    const visited = [];
    for (const range of cleared) {
      visited.push(range);
      cleared.clear();
    }
    assert.deepStrictEqual(visited, v([[1, 2]]));

    assert.strictEqual(Class.prototype[Symbol.iterator],
                       Class.prototype.values);
  }

  {
    // forEach().
    const set = from([[1, 2], [3, 4], [5, 6]]);
    const calls = [];
    const thisArg = {};
    set.forEach(function(start, end, object) {
      assert.strictEqual(this, thisArg);
      assert.strictEqual(object, set);
      calls.push([start, end]);
      set.deleteRange(v(3), v(4));
    }, thisArg);
    assert.deepStrictEqual(calls, v([[1, 2], [5, 6]]));
    assert.throws(() => set.forEach(), { code: 'ERR_INVALID_ARG_TYPE' });
  }

  {
    // Creation from an iterable, in any order, and from another set.
    const set = from([[30, 40], [10, 20], [15, 31], [50, 50], [60, 61]]);
    assert.deepStrictEqual(set.toArray(), v([[10, 40], [60, 61]]));
    const copy = Class.from(set);
    copy.add(v(0));
    assert.deepStrictEqual(set.toArray(), v([[10, 40], [60, 61]]));
    assert.deepStrictEqual(copy.toArray(), v([[0, 1], [10, 40], [60, 61]]));
    for (const invalid of [[1], [null], ['ab']]) {
      assert.throws(() => Class.from(invalid),
                    { code: 'ERR_INVALID_ARG_TYPE' });
    }
    assert.throws(() => Class.from(v([[1, 2], [5, 3]])),
                  { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => Class.from(5), TypeError);
  }

  {
    // Validation.
    const set = from([[1, 5]]);
    const wrongType = typeof v(0) === 'bigint' ? 1 : 1n;
    for (const value of [undefined, null, '1', {}, wrongType]) {
      assert.throws(() => set.add(value), { code: 'ERR_INVALID_ARG_TYPE' });
      for (const method of ['addRange', 'deleteRange', 'hasRange', 'overlaps',
                            'ranges', 'gaps']) {
        assert.throws(() => set[method](value, v(3)),
                      { code: 'ERR_INVALID_ARG_TYPE' });
        assert.throws(() => set[method](v(0), value),
                      { code: 'ERR_INVALID_ARG_TYPE' });
        assert.throws(() => set[method](v(3), v(2)),
                      { code: 'ERR_OUT_OF_RANGE' });
      }
    }
    const OtherClass = Class === RangeSet ? BigIntRangeSet : RangeSet;
    for (const other of [undefined, null, {}, new Set(), [], new OtherClass()]) {
      for (const method of ['union', 'intersection', 'difference',
                            'symmetricDifference', 'isSubsetOf',
                            'isSupersetOf', 'isDisjointFrom']) {
        assert.throws(() => set[method](other), {
          code: 'ERR_INVALID_ARG_TYPE',
          message: new RegExp(`an instance of ${name}\\b`),
        });
      }
    }
    assert.deepStrictEqual(set.toArray(), v([[1, 5]]));
  }

  {
    // Inspection.
    const set = from([[1, 5], [7, 8]]);
    const n = typeof v(0) === 'bigint' ? 'n' : '';
    assert.strictEqual(inspect(set),
                       `${name}(2) [ [ 1${n}, 5${n} ], [ 7${n}, 8${n} ] ]`);
    assert.strictEqual(inspect({ a: { b: set } }, { depth: 1 }),
                       `{ a: { b: [${name}] } }`);
    assert.strictEqual(Object.prototype.toString.call(set), `[object ${name}]`);
  }

  // Random changes give the same results as a Set of integers. The first of
  // these has few ranges, and the others have enough for many chunks.
  for (const [span, longest, steps] of [[60, 12, 3000], [6000, 6, 9000],
                                        [6000, 600, 3000]]) {
    const rand = random(span + longest);
    const set = new Class();
    const model = new Set();
    function compare() {
      const expected = rangesOf((i) => model.has(i), 0, span + longest);
      assert.deepStrictEqual(set.toArray(), v(expected));
      assert.deepStrictEqual([...set], v(expected));
      assert.strictEqual(set.size, expected.length);
      assert.strictEqual(set.count(), v(model.size));
      assert.deepStrictEqual(set.first(), expected[0] && v(expected[0]));
      assert.deepStrictEqual(set.last(), expected.length === 0 ?
        undefined : v(expected.at(-1)));
      const start = rand(span);
      const end = start + rand(span);
      assert.deepStrictEqual(
        [...set.ranges(v(start), v(end))],
        v(rangesOf((i) => model.has(i), start, end)));
      assert.deepStrictEqual(
        [...set.gaps(v(start), v(end))],
        v(rangesOf((i) => !model.has(i), start, end)));
    }
    for (let step = 0; step < steps; step++) {
      const start = rand(span);
      const end = start + rand(longest);
      // Mostly add at first, and mostly remove at the end.
      const adding = rand(steps) > step;
      if (rand(4) === 0) {
        if (adding) {
          set.add(v(start));
          model.add(start);
        } else {
          assert.strictEqual(set.delete(v(start)), model.delete(start));
        }
      } else if (adding) {
        set.addRange(v(start), v(end));
        for (let i = start; i < end; i++) model.add(i);
      } else {
        set.deleteRange(v(start), v(end));
        for (let i = start; i < end; i++) model.delete(i);
      }
      const from = rand(span);
      const to = from + rand(longest);
      let all = true;
      let any = false;
      for (let i = from; i < to; i++) {
        if (model.has(i)) any = true;
        else all = false;
      }
      assert.strictEqual(set.has(v(from)), model.has(from));
      assert.strictEqual(set.hasRange(v(from), v(to)), all);
      assert.strictEqual(set.overlaps(v(from), v(to)), any);
      if (step % (span / 60) === 0) compare();
    }
    compare();
    set.deleteRange(v(0), v(span + longest));
    model.clear();
    compare();
  }

  {
    // Set operations give the same results as those of Set.
    const rand = random(5);
    const operations = ['union', 'intersection', 'difference',
                        'symmetricDifference'];
    const comparisons = ['isSubsetOf', 'isSupersetOf', 'isDisjointFrom'];
    function check(a, b) {
      const [setA, setB] = [a, b].map((model) => {
        const set = new Class();
        for (const i of model) set.add(v(i));
        return set;
      });
      const before = [setA.toArray(), setB.toArray()];
      for (const operation of operations) {
        const expected = a[operation](b);
        const result = setA[operation](setB);
        assert.ok(result instanceof Class);
        assert.deepStrictEqual(
          result.toArray(), v(rangesOf((i) => expected.has(i), 0, 5000)));
        assert.strictEqual(result.count(), v(expected.size));
        // The result is a set of its own that can be changed.
        result.addRange(v(0), v(5000));
        assert.strictEqual(result.size, 1);
      }
      for (const comparison of comparisons) {
        assert.strictEqual(setA[comparison](setB), a[comparison](b));
      }
      assert.deepStrictEqual([setA.toArray(), setB.toArray()], before);
      assert.deepStrictEqual(setA.union(setA).toArray(), before[0]);
      assert.strictEqual(setA.difference(setA).size, 0);
    }
    const make = (span, density) => {
      const model = new Set();
      for (let i = 0; i < span; i++) if (rand(100) < density) model.add(i);
      return model;
    };
    for (let round = 0; round < 300; round++) {
      check(make(rand(12), rand(101)), make(rand(12), rand(101)));
    }
    for (const [spanA, spanB, density] of [[4000, 4000, 50], [4000, 3, 50],
                                           [3000, 4000, 5], [4000, 0, 50]]) {
      const a = make(spanA, density);
      const b = make(spanB, density);
      check(a, b);
      check(b, a);
      check(a, a.union(b));
      check(a.difference(b), b);
    }
  }

  {
    // Changing a set in ways that split, empty and join many chunks.
    const n = 20000;
    const set = new Class();
    for (let i = 0; i < n; i++) set.add(v(2 * i));
    assert.strictEqual(set.size, n);
    for (let i = n - 1; i >= 0; i--) set.add(v(-2 * i));
    assert.strictEqual(set.size, 2 * n - 1);
    set.deleteRange(v(-n), v(n));
    assert.strictEqual(set.size, n - 1);
    assert.strictEqual(set.overlaps(v(-n), v(n)), false);
    assert.strictEqual(set.has(v(-n - 2)), true);
    assert.strictEqual(set.has(v(n)), true);
    for (let i = 0; i < n; i++) if (i % 100 !== 0) set.delete(v(2 * i));
    assert.strictEqual(set.count(), v(n / 2 - 1 + n / 200));
    set.addRange(v(-3 * n), v(3 * n));
    assert.deepStrictEqual(set.toArray(), v([[-3 * n, 3 * n]]));
  }
}

{
  // The limits of RangeSet.
  const { MAX_SAFE_INTEGER: max, MIN_SAFE_INTEGER: min } = Number;
  const set = new RangeSet();
  set.add(max - 1).add(min);
  assert.deepStrictEqual([...set], [[min, min + 1], [max - 1, max]]);
  assert.deepStrictEqual([...set.gaps(min, max)], [[min + 1, max - 1]]);
  set.addRange(min, max);
  assert.strictEqual(set.size, 1);
  assert.throws(() => set.add(max), { code: 'ERR_OUT_OF_RANGE' });
  for (const value of [1.5, NaN, Infinity, max + 1]) {
    assert.throws(() => set.add(value), { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => set.addRange(0, value), { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => set.addRange(value, max), { code: 'ERR_OUT_OF_RANGE' });
  }

  // -0 is 0.
  const zero = new RangeSet().add(-0);
  assert.strictEqual(zero.has(-0), true);
  assert.deepStrictEqual(zero.toArray(), [[0, 1]]);
  assert.deepStrictEqual(RangeSet.from([[-5, -0]]).toArray(), [[-5, 0]]);
  assert.deepStrictEqual([...zero.ranges(-0, 5)], [[0, 1]]);
  assert.deepStrictEqual([...new RangeSet().gaps(-0, 5)], [[0, 5]]);
}

{
  // BigIntRangeSet holds bigints of any size.
  const network = 0x20010db8n << 96n;
  const set = new BigIntRangeSet();
  set.addRange(network, network + (1n << 96n));
  set.deleteRange(network + (1n << 64n), network + (2n << 64n));
  assert.strictEqual(set.size, 2);
  assert.strictEqual(set.count(), (1n << 96n) - (1n << 64n));
  assert.strictEqual(set.has(network + (1n << 64n) - 1n), true);
  assert.strictEqual(set.has(network + (1n << 64n)), false);
}
