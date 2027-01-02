// Flags: --experimental-random
'use strict';

require('../common');
const assert = require('node:assert');
const { test } = require('node:test');
const { Permutation, SeededRandom } = require('node:util/random');

test('contains every number once', () => {
  // The implementation changes after 4096.
  for (const size of [1, 2, 3, 10, 4095, 4096, 4097, 4160, 4161, 65_536,
                      1_000_003]) {
    const permutation = new SeededRandom(1).permutation(size);
    assert.ok(permutation instanceof Permutation);
    assert.strictEqual(permutation.size, size);
    const seen = new Uint8Array(size);
    for (let i = 0; i < size; i++) seen[permutation.get(i)]++;
    assert.ok(seen.every((count) => count === 1), `${size}`);
  }
});

test('iterator', () => {
  for (const size of [10, 5000]) {
    const permutation = new SeededRandom(1).permutation(size);
    const values = [...permutation];
    assert.strictEqual(values.length, size);
    assert.deepStrictEqual(values, values.map((_, i) => permutation.get(i)));
  }
});

test('large sizes', () => {
  for (const size of [2 ** 31, 2 ** 32 + 1, 2 ** 50 - 1, 2 ** 50]) {
    const permutation = new SeededRandom(1).permutation(size);
    const seen = new Set();
    let sum = 0;
    for (let i = 0; i < 10_000; i++) {
      for (const index of [i, size - 1 - i]) {
        const value = permutation.get(index);
        assert.ok(Number.isInteger(value) && value >= 0 && value < size);
        seen.add(value);
        sum += value / size;
      }
    }
    assert.strictEqual(seen.size, 20_000);
    assert.ok(Math.abs(sum / 20_000 - 0.5) < 0.012, `${sum}`);
  }
});

test('all orders of a small permutation are equally likely', () => {
  const random = new SeededRandom(1);
  const counts = new Map();
  for (let i = 0; i < 60_000; i++) {
    const key = [...random.permutation(4)].join();
    counts.set(key, (counts.get(key) ?? 0) + 1);
  }
  assert.strictEqual(counts.size, 24);
  for (const count of counts.values()) {
    assert.ok(Math.abs(count - 2500) < 250, `${count}`);
  }
});

test('there is no pattern in a large permutation', () => {
  const size = 1_000_003;
  const n = 400_000;
  const permutation = new SeededRandom(1).permutation(size);
  const row = Math.ceil(Math.sqrt(size));
  // The differences between neighbors, and between those that share a half in
  // the implementation.
  for (const distance of [1, row]) {
    const counts = new Float64Array(64);
    for (let i = 0; i < n; i++) {
      const difference =
        permutation.get(i + distance) - permutation.get(i) + size;
      counts[Math.floor(difference % size / size * 64)]++;
    }
    let chi = 0;
    for (const count of counts) chi += (count - n / 64) ** 2 / (n / 64);
    // The mean is 63 and the standard deviation is 11.2.
    assert.ok(chi < 125, `${chi}`);
  }
});

test('depends on the seed', () => {
  for (const size of [100, 1e9]) {
    const values = (seed) => {
      const permutation = new SeededRandom(seed).permutation(size);
      return Array.from({ length: 100 }, (_, i) => permutation.get(i));
    };
    assert.deepStrictEqual(values(1), values(1));
    assert.notDeepStrictEqual(values(1), values(2));
  }
});

test('invalid arguments', () => {
  const random = new SeededRandom(1);
  assert.throws(() => new Permutation(), { code: 'ERR_ILLEGAL_CONSTRUCTOR' });
  assert.throws(() => random.permutation('1'), { code: 'ERR_INVALID_ARG_TYPE' });
  for (const count of [0, -1, 1.5, NaN, 2 ** 50 + 1]) {
    assert.throws(() => random.permutation(count), { code: 'ERR_OUT_OF_RANGE' });
  }
  const permutation = random.permutation(10);
  assert.throws(() => permutation.get('1'), { code: 'ERR_INVALID_ARG_TYPE' });
  for (const index of [-1, 10, 0.5]) {
    assert.throws(() => permutation.get(index), { code: 'ERR_OUT_OF_RANGE' });
  }
});
