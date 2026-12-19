// Flags: --experimental-collections --no-warnings
'use strict';

require('../common');
const assert = require('node:assert');
const { test } = require('node:test');
const { inspect } = require('node:util');

const {
  BigIntIntervalTree,
  IntervalTree,
} = require('node:collections/range');

test('BigIntIntervalTree gives the same results as IntervalTree', () => {
  let seed = 7;
  const rand = (n) => {
    seed = (Math.imul(seed, 1103515245) + 12345) >>> 0;
    return (seed >>> 8) % n;
  };
  const toBigInt = (entries) =>
    entries.map(([low, high, ...value]) => [BigInt(low), BigInt(high), ...value]);

  for (const bounds of ['closed', 'half-open']) {
    const numbers = new IntervalTree({ bounds });
    const bigints = new BigIntIntervalTree({ bounds });
    assert.strictEqual(bigints.bounds, bounds);
    function check(method, ...args) {
      assert.deepStrictEqual(
        [...bigints[method](...args.map(BigInt))],
        toBigInt([...numbers[method](...args)]));
    }
    for (let step = 0; step < 3000; step++) {
      const low = rand(100) - 50;
      const high = low + rand(20);
      const value = rand(3);
      if (rand(3) !== 0) {
        numbers.add(low, high, value);
        bigints.add(BigInt(low), BigInt(high), value);
      } else {
        assert.strictEqual(bigints.has(BigInt(low), BigInt(high), value),
                           numbers.has(low, high, value));
        assert.strictEqual(bigints.delete(BigInt(low), BigInt(high), value),
                           numbers.delete(low, high, value));
      }
      assert.strictEqual(bigints.size, numbers.size);
      if (step % 10 === 0) {
        check('overlapping', low, high);
        check('containing', low);
      }
      if (step % 100 === 0) {
        check('entries');
        check('keys');
        assert.deepStrictEqual(bigints.toArray(), toBigInt(numbers.toArray()));
        assert.deepStrictEqual([...bigints.values()], [...numbers.values()]);
      }
    }
    const entries = numbers.toArray().reverse();
    assert.deepStrictEqual(
      BigIntIntervalTree.from(toBigInt(entries), { bounds }).toArray(),
      toBigInt(IntervalTree.from(entries, { bounds }).toArray()));

    // Iterators are live.
    const iterator = bigints.entries();
    const [low] = iterator.next().value;
    bigints.clear();
    bigints.add(low - 1n, low, 'before').add(low + 1n, low + 2n, 'after');
    assert.deepStrictEqual([...iterator], [[low + 1n, low + 2n, 'after']]);
  }
});

test('BigIntIntervalTree', () => {
  const tree = new BigIntIntervalTree();
  const big = 2n ** 100n;
  tree.add(big, big + 10n, 'a').add(big + 1n, big + 2n, 'b').add(0n, 1n, 'c');
  assert.deepStrictEqual([...tree.containing(big + 2n)],
                         [[big, big + 10n, 'a'], [big + 1n, big + 2n, 'b']]);
  assert.deepStrictEqual([...tree.overlapping(big + 3n, big + 4n)],
                         [[big, big + 10n, 'a']]);
  const calls = [];
  tree.forEach((value, low, high) => calls.push([low, high, value]));
  assert.deepStrictEqual(calls, tree.toArray());

  for (const args of [[1, 2n], [1n, 2], ['1', 2n], [1n], [1n, Infinity]]) {
    for (const method of ['add', 'has', 'delete', 'overlapping']) {
      assert.throws(() => tree[method](...args),
                    { code: 'ERR_INVALID_ARG_TYPE' });
    }
  }
  assert.throws(() => tree.containing(1), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => tree.add(2n, 1n), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => BigIntIntervalTree.from([[1, 2]]),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new IntervalTree().add(1n, 2n),
                { code: 'ERR_INVALID_ARG_TYPE' });

  const small = BigIntIntervalTree.from([[1n, 2n, 'x']]);
  assert.strictEqual(inspect(small),
                     "BigIntIntervalTree(1) [ [ 1n, 2n, 'x' ] ]");
  assert.strictEqual(Object.prototype.toString.call(small),
                     '[object BigIntIntervalTree]');
  assert.strictEqual(Object.prototype.toString.call(small.values()),
                     '[object BigIntIntervalTree Iterator]');
});
