// Flags: --experimental-collections --no-warnings
'use strict';

require('../common');
const assert = require('node:assert');
const { inspect } = require('node:util');

const { TopK } = require('node:collections/sketch');

// Pseudorandom numbers from 0 to 1, the same in each run.
let state = 1;
function random() {
  state ^= state << 13;
  state ^= state >>> 17;
  state ^= state << 5;
  return (state >>> 0) / 2 ** 32;
}

// Checks everything that the documentation guarantees against exact counts.
function check(topK, exact) {
  let total = 0;
  for (const count of exact.values()) total += count;
  assert.strictEqual(topK.total, total);
  assert.ok(topK.size <= topK.capacity);
  assert.ok(topK.maxError <= total / topK.capacity);

  const items = topK.top();
  assert.strictEqual(items.length, topK.size);
  const stored = new Set();
  let previous;
  for (const item of items) {
    const { key, count, error } = item;
    const actual = exact.get(key);
    assert.ok(actual <= count, `${key}: ${actual} > ${count}`);
    assert.ok(actual >= count - error, `${key}: ${actual} < ${count} - ${error}`);
    assert.ok(error <= topK.maxError);
    assert.deepStrictEqual(topK.get(key), item);
    if (previous !== undefined) {
      assert.ok(previous.count > count ||
                (previous.count === count && previous.error <= error));
    }
    previous = item;
    stored.add(key);
  }
  assert.strictEqual(stored.size, items.length);
  for (const [key, count] of exact) {
    if (stored.has(key)) continue;
    assert.strictEqual(topK.get(key), undefined);
    assert.ok(count <= topK.maxError);
  }
  const lowest = items.length < topK.capacity ? 0 : items.at(-1).count;
  assert.strictEqual(topK.maxError, lowest);
}

function addTo(exact, key, count) {
  exact.set(key, (exact.get(key) ?? 0) + count);
}

{
  // All counts are exact until a key is replaced.
  const topK = new TopK({ capacity: 3 });
  assert.strictEqual(topK.capacity, 3);
  assert.strictEqual(topK.size, 0);
  assert.strictEqual(topK.total, 0);
  assert.strictEqual(topK.maxError, 0);
  assert.deepStrictEqual(topK.top(), []);
  assert.strictEqual(topK.get('a'), undefined);
  assert.strictEqual(topK.add('a'), topK);
  topK.add('b', 5).add('a').add('c', 1);
  assert.strictEqual(topK.size, 3);
  assert.strictEqual(topK.total, 8);
  assert.deepStrictEqual(topK.top(), [
    { key: 'b', count: 5, error: 0 },
    { key: 'a', count: 2, error: 0 },
    { key: 'c', count: 1, error: 0 },
  ]);
  assert.strictEqual(topK.maxError, 1);

  // The new key takes over the lowest count, as its error.
  topK.add('d', 2);
  assert.strictEqual(topK.get('c'), undefined);
  assert.deepStrictEqual(topK.get('d'), { key: 'd', count: 3, error: 1 });
  assert.strictEqual(topK.maxError, 2);
  assert.deepStrictEqual(topK.top(2).map(({ key }) => key), ['b', 'd']);
  assert.deepStrictEqual(topK.top(0), []);
  assert.strictEqual(topK.top(10).length, 3);

  // Adding 0 has no effect, and does not replace a key.
  topK.add('e', 0).add('d', 0);
  assert.strictEqual(topK.get('e'), undefined);
  assert.strictEqual(topK.get('d').count, 3);
  assert.strictEqual(topK.total, 10);

  // Of the same count, the smaller error comes first.
  topK.add('a');
  assert.deepStrictEqual(topK.top().map(({ key }) => key), ['b', 'a', 'd']);

  // An item is a copy.
  topK.get('a').count = 100;
  assert.strictEqual(topK.get('a').count, 3);

  topK.clear();
  assert.strictEqual(topK.size, 0);
  assert.strictEqual(topK.total, 0);
  assert.strictEqual(topK.maxError, 0);
  assert.strictEqual(topK.get('b'), undefined);
  topK.add('x').add('y').add('z');
  assert.deepStrictEqual(topK.top().map(({ error }) => error), [0, 0, 0]);
}

{
  // Keys of any type are compared as in a Map.
  const topK = new TopK({ capacity: 10 });
  const object = {};
  topK.add(object).add(object).add({}).add(NaN).add(NaN).add(1).add('1');
  topK.add(-0).add(0).add(undefined);
  assert.strictEqual(topK.get(object).count, 2);
  assert.strictEqual(topK.get(NaN).count, 2);
  assert.strictEqual(topK.get(1).count, 1);
  assert.strictEqual(topK.get(undefined).count, 1);
  assert.deepStrictEqual(topK.get(-0), { key: 0, count: 2, error: 0 });
  assert.strictEqual(topK.size, 7);

  const small = new TopK({ capacity: 1 }).add(1).add(-0);
  assert.deepStrictEqual(small.top(), [{ key: 0, count: 2, error: 1 }]);
}

{
  // Random streams, from skewed to uniform, with counts of 1 and others.
  for (const capacity of [1, 2, 3, 10, 64]) {
    for (const skew of [1, 2, 6]) {
      for (const maxCount of [1, 10]) {
        const topK = new TopK({ capacity });
        const exact = new Map();
        for (let i = 1; i <= 2000; i++) {
          const key = Math.floor(200 * random() ** skew);
          const count = 1 + Math.floor(maxCount * random());
          topK.add(key, count);
          addTo(exact, key, count);
          if (i < 100 || i % 500 === 0) check(topK, exact);
        }
      }
    }
  }

  // New keys at the end, which replace each other and not the frequent one.
  const topK = new TopK({ capacity: 10 });
  const exact = new Map();
  for (let i = 0; i < 5000; i++) {
    const key = i < 1000 ? 'frequent' : i;
    topK.add(key);
    addTo(exact, key, 1);
  }
  check(topK, exact);
  assert.deepStrictEqual(topK.top(1),
                         [{ key: 'frequent', count: 1000, error: 0 }]);
}

{
  // A key that one sketch has replaced, and that the other one stores. It could
  // have been added to the first one as often as the lowest count there.
  const createReplaced = () =>
    new TopK({ capacity: 2 }).add('a').add('b', 5).add('c', 2);
  const createExact = () => new TopK({ capacity: 2 }).add('a', 7);
  const expected = [
    { key: 'a', count: 10, error: 3 },
    { key: 'b', count: 5, error: 0 },
  ];
  assert.strictEqual(createReplaced().maxError, 3);
  assert.deepStrictEqual(createReplaced().merge(createExact()).top(), expected);
  assert.deepStrictEqual(createExact().merge(createReplaced()).top(), expected);
}

{
  // merge()
  for (const capacity of [1, 2, 5, 40]) {
    for (const length of [0, 3, 30, 1000]) {
      const topK = new TopK({ capacity });
      const exact = new Map();
      for (let part = 0; part < 4; part++) {
        const other = new TopK({ capacity });
        const otherExact = new Map();
        for (let i = 0; i < length; i++) {
          // Some keys are in all parts, and others only in one.
          const key = random() < 0.5 ? Math.floor(30 * random() ** 3) :
            `${part}:${Math.floor(50 * random())}`;
          other.add(key);
          addTo(otherExact, key, 1);
        }
        const before = other.top();
        assert.strictEqual(topK.merge(other), topK);
        assert.deepStrictEqual(other.top(), before);
        check(other, otherExact);
        for (const [key, count] of otherExact) addTo(exact, key, count);
        check(topK, exact);
        // The result can be added to.
        for (let i = 0; i < length; i++) {
          const key = Math.floor(100 * random() ** 2);
          topK.add(key);
          addTo(exact, key, 1);
        }
        check(topK, exact);
      }
      // A sketch can be merged with itself.
      topK.merge(topK);
      for (const [key, count] of exact) exact.set(key, count * 2);
      check(topK, exact);
    }
  }
}

{
  // Validation.
  for (const options of [undefined, null, 5]) {
    assert.throws(() => new TopK(options), { code: 'ERR_INVALID_ARG_TYPE' });
  }
  for (const capacity of [undefined, '1', null]) {
    assert.throws(() => new TopK({ capacity }), { code: 'ERR_INVALID_ARG_TYPE' });
  }
  for (const capacity of [0, -1, 1.5, NaN, 2 ** 23 + 1]) {
    assert.throws(() => new TopK({ capacity }), { code: 'ERR_OUT_OF_RANGE' });
  }
  const topK = new TopK({ capacity: 2 }).add('a');
  for (const count of ['1', null, 1n]) {
    assert.throws(() => topK.add('b', count), { code: 'ERR_INVALID_ARG_TYPE' });
  }
  for (const count of [-1, NaN, Infinity]) {
    assert.throws(() => topK.add('b', count), { code: 'ERR_OUT_OF_RANGE' });
  }
  assert.throws(() => topK.top('1'), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => topK.top(-1), { code: 'ERR_OUT_OF_RANGE' });
  for (const other of [undefined, null, {}, new Map()]) {
    assert.throws(() => topK.merge(other), { code: 'ERR_INVALID_ARG_TYPE' });
  }
  assert.throws(() => topK.merge(new TopK({ capacity: 3 })),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.strictEqual(topK.total, 1);
  assert.deepStrictEqual(topK.top(), [{ key: 'a', count: 1, error: 0 }]);
}

{
  // Inspection.
  const topK = new TopK({ capacity: 2 }).add('a', 3).add('b').add('c');
  assert.strictEqual(
    inspect(topK), 'TopK { capacity: 2, size: 2, total: 5, maxError: 2 }');
  assert.strictEqual(inspect({ a: { b: topK } }, { depth: 1 }),
                     '{ a: { b: [TopK] } }');
  assert.strictEqual(Object.prototype.toString.call(topK), '[object TopK]');
  assert.strictEqual(topK[Symbol.iterator], undefined);
}
