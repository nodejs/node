// Flags: --experimental-random
'use strict';

require('../common');
const assert = require('node:assert');
const { test } = require('node:test');
const { createHistogram } = require('node:perf_hooks');
const { SeededRandom } = require('node:util/random');

test('choose()', () => {
  const random = new SeededRandom(1);
  const list = Array.from({ length: 1000 }, (_, i) => i);
  const copy = [...list];
  for (const count of [0, 1, 2, 100, 125, 126, 500, 1000]) {
    const chosen = random.choose(list, count);
    assert.strictEqual(chosen.length, count);
    assert.strictEqual(new Set(chosen).size, count);
    assert.ok(chosen.every((value) => list.includes(value)));
  }
  assert.deepStrictEqual(list, copy);
  assert.deepStrictEqual(random.choose([], 0), []);
  assert.deepStrictEqual(random.choose(new Uint8Array([7]), 1), [7]);

  // All ordered pairs are equally likely, with both algorithms.
  for (const length of [4, 40]) {
    const list = Array.from({ length }, (_, i) => i);
    const counts = new Map();
    const rounds = 400 * length * (length - 1);
    for (let i = 0; i < rounds; i++) {
      const key = random.choose(list, 2).join();
      counts.set(key, (counts.get(key) ?? 0) + 1);
    }
    assert.strictEqual(counts.size, length * (length - 1));
    let chi2 = 0;
    for (const count of counts.values()) chi2 += (count - 400) ** 2 / 400;
    const freedom = counts.size - 1;
    assert.ok(chi2 < freedom + 5 * Math.sqrt(2 * freedom), `chi2 ${chi2}`);
  }

  for (const count of [-1, 3, 1.5]) {
    assert.throws(() => random.choose([1, 2], count),
                  { code: 'ERR_OUT_OF_RANGE' });
  }
  assert.throws(() => random.choose('ab', 1), { code: 'ERR_INVALID_ARG_TYPE' });
});

test('choose() with weights', () => {
  const random = new SeededRandom(1);
  const list = ['a', 'b', 'c', 'never'];
  const weights = [1, 2, 5, 0];
  const counts = {};
  const rounds = 40_000;
  for (let i = 0; i < rounds; i++) {
    const key = random.choose(list, 2, { weights }).join('');
    counts[key] = (counts[key] ?? 0) + 1;
  }
  const expected = {
    ab: 1 / 8 * 2 / 7, ac: 1 / 8 * 5 / 7, ba: 2 / 8 * 1 / 6,
    bc: 2 / 8 * 5 / 6, ca: 5 / 8 * 1 / 3, cb: 5 / 8 * 2 / 3,
  };
  assert.deepStrictEqual(Object.keys(counts).sort(), Object.keys(expected));
  for (const [key, p] of Object.entries(expected)) {
    assert.ok(Math.abs(counts[key] / rounds - p) <
              5 * Math.sqrt(p * (1 - p) / rounds), key);
  }

  assert.strictEqual(random.choose(list, 3, { weights }).length, 3);
  for (const [count, weights] of [[4, [1, 2, 5, 0]], [1, [0, 0, 0, 0]],
                                  [1, [1, -1, 1, 1]]]) {
    assert.throws(() => random.choose(list, count, { weights }),
                  { code: 'ERR_OUT_OF_RANGE' });
  }
  assert.throws(() => random.choose(list, 1, { weights: [1] }),
                { code: 'ERR_INVALID_ARG_VALUE' });
});

test('typed arrays', () => {
  const random = new SeededRandom(1);
  const array = new Uint16Array(100).map((_, i) => i);
  assert.strictEqual(random.shuffle(array), array);
  assert.notDeepStrictEqual(array, array.toSorted());
  assert.deepStrictEqual(array.toSorted(),
                         new Uint16Array(100).map((_, i) => i));
  assert.ok(array.includes(random.pick(array)));
  assert.strictEqual(random.pick(new BigInt64Array([5n])), 5n);

  // The values are those of a Float64Array, converted.
  const reference = new SeededRandom(1).normal(0, 100).fill(new Float64Array(1000));
  for (const Type of [Float32Array, Int8Array, Uint8ClampedArray, Int32Array,
                      Float16Array]) {
    assert.deepStrictEqual(new SeededRandom(1).normal(0, 100).fill(new Type(1000)),
                           new Type(reference));
  }
  for (const array of [new BigInt64Array(1), new BigUint64Array(1),
                       new DataView(new ArrayBuffer(8)), [], undefined]) {
    assert.throws(() => random.normal().fill(array),
                  { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => random.dirichlet([1]).fill(array),
                  { code: 'ERR_INVALID_ARG_TYPE' });
  }
});

test('truncate()', () => {
  const random = new SeededRandom(1);
  for (const value of random.normal(50, 20).truncate(0, 100)
         .fill(new Float64Array(10_000))) {
    assert.ok(value >= 0 && value <= 100);
  }
  const counts = new Float64Array(5);
  for (const value of random.int(1, 6).truncate(2, 4).fill(
    new Float64Array(3000))) counts[value]++;
  assert.ok(counts[2] > 850 && counts[3] > 850 && counts[4] > 850);
  const half = random.normal().truncate(1, Infinity);
  assert.ok(half.fill(new Float64Array(100)).every((value) => value >= 1));

  assert.throws(() => random.normal().truncate(2, 1),
                { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => random.normal().truncate(NaN, 1),
                { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => random.normal().truncate(0, NaN),
                { code: 'ERR_OUT_OF_RANGE' });
  // Does not run forever if there are no such values.
  assert.throws(() => random.uniform().truncate(2, 3).sample(),
                { code: 'ERR_OPERATION_FAILED' });
});

test('empirical()', () => {
  const random = new SeededRandom(1);
  const histogram = createHistogram();
  assert.throws(() => random.empirical(histogram),
                { code: 'ERR_INVALID_ARG_VALUE' });
  histogram.record(5);
  histogram.record(5);
  histogram.record(5);
  histogram.record(1e9);
  const counts = { low: 0, high: 0 };
  for (const value of random.empirical(histogram)
         .fill(new Float64Array(40_000))) {
    if (value === 5) counts.low++;
    else if (Math.abs(value / 1e9 - 1) < 1e-3) counts.high++;
  }
  assert.strictEqual(counts.low + counts.high, 40_000);
  assert.ok(Math.abs(counts.low - 30_000) < 500);

  assert.strictEqual(
    random.empirical([3], { interpolate: true }).sample(), 3);
  // The data is copied.
  const data = [1, 1];
  const sampler = random.empirical(data);
  data.fill(2);
  assert.strictEqual(sampler.sample(), 1);

  for (const args of [
    [[]], [[1, 2], { weights: [1] }],
    [[1], { weights: [1], interpolate: true }],
    [histogram, { interpolate: true }],
  ]) {
    assert.throws(() => random.empirical(...args),
                  { code: 'ERR_INVALID_ARG_VALUE' });
  }
  assert.throws(() => random.empirical([NaN]), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => random.empirical(5), { code: 'ERR_INVALID_ARG_TYPE' });
});

function covariance(rows, size) {
  const count = rows.length / size;
  const mean = new Array(size).fill(0);
  for (let i = 0; i < rows.length; i++) mean[i % size] += rows[i] / count;
  const result = Array.from({ length: size }, () => new Array(size).fill(0));
  for (let row = 0; row < count; row++) {
    for (let i = 0; i < size; i++) {
      for (let j = 0; j < size; j++) {
        result[i][j] += (rows[row * size + i] - mean[i]) *
                        (rows[row * size + j] - mean[j]) / count;
      }
    }
  }
  return { mean, result };
}

for (const options of [1, { source: Math.random }]) {
  test(`vectors, ${typeof options}`, () => {
    const random = new SeededRandom(options);
    const count = 100_000;
    const p = [0.1, 0, 0.6, 0.3];
    const alphas = [0.5, 2, 1.5];
    const matrix = [[4, 1, 0], [1, 2, -1], [0, -1, 1]];
    for (const [sampler, mean, expected] of [
      [random.multinomial(50, p), p.map((p) => 50 * p),
       p.map((x, i) => p.map((y, j) => 50 * (i === j ? x * (1 - x) : -x * y)))],
      [random.dirichlet(alphas), alphas.map((a) => a / 4),
       alphas.map((x, i) => alphas.map(
         (y, j) => (i === j ? x / 4 * (1 - x / 4) : -x * y / 16) / 5))],
      [random.multivariateNormal([1, 2, 3], matrix), [1, 2, 3], matrix],
    ]) {
      const { size } = sampler;
      assert.strictEqual(size, mean.length);
      assert.strictEqual(sampler.sample().length, size);
      const rows = sampler.fill(new Float64Array(count * size));
      const actual = covariance(rows, size);
      for (let i = 0; i < size; i++) {
        // Six standard errors, because one of the sources has no seed.
        const error = 6 * Math.sqrt(expected[i][i] / count);
        assert.ok(Math.abs(actual.mean[i] - mean[i]) <= error + 1e-12);
        for (let j = 0; j < size; j++) {
          const scale = Math.sqrt(expected[i][i] * expected[j][j]);
          assert.ok(Math.abs(actual.result[i][j] - expected[i][j]) <=
                    0.04 * scale + 1e-12, `${actual.result} ${expected}`);
        }
      }
      if (size > 1) {
        assert.throws(() => sampler.fill(new Float64Array(size + 1)),
                      { code: 'ERR_INVALID_ARG_VALUE' });
      }
    }
  });
}

test('vector edge cases', () => {
  const random = new SeededRandom(1);
  for (const row of [random.multinomial(1e12, [3, 1, 0]).sample(),
                     random.multinomial(1e12, [0, 3, 1]).sample()]) {
    assert.strictEqual(row[0] + row[1] + row[2], 1e12);
  }
  assert.deepStrictEqual([...random.multinomial(0, [1, 1]).sample()], [0, 0]);
  assert.deepStrictEqual([...random.multinomial(9, [0, 1, 0]).sample()],
                         [0, 9, 0]);
  const tiny = random.dirichlet([1e-300, 1e-300]).fill(new Float64Array(200));
  assert.ok(tiny.every((value) => value === 0 || value === 1));
  // Semidefinite.
  const [x, y] = random.multivariateNormal([0, 0], [[1, 1], [1, 1]]).sample();
  assert.ok(Math.abs(x - y) < 1e-12);

  for (const matrix of [
    [[1]], [[1, 0]], [[1, 0], [0]], [[1, 0.5], [0.4, 1]], [[1, 2], [2, 1]],
    [[0, 1], [1, 0]], [[-1, 0], [0, 1]],
  ]) {
    assert.throws(() => random.multivariateNormal([0, 0], matrix),
                  { code: 'ERR_INVALID_ARG_VALUE' });
  }
  assert.throws(() => random.dirichlet([0]), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => random.hypergeometric(5, 6, 1),
                { code: 'ERR_OUT_OF_RANGE' });
  assert.strictEqual(random.hypergeometric(0, 0, 0).sample(), 0);
  assert.strictEqual(random.hypergeometric(9, 9, 4).sample(), 4);
});

test('tails', () => {
  // The smallest possible values of a source are far beyond the 8.6 standard
  // deviations that 53 bits allow for.
  const random = new SeededRandom({ source: () => 0 });
  assert.ok(random.normal().sample() > 12);
  assert.ok(random.exponential().sample() > 72);
  assert.ok(random.laplace().sample() < -72);
  assert.ok(random.logistic().sample() < -72);

  // The upper tails need the largest value, followed by the smallest ones.
  const create = () => {
    let calls = 0;
    return new SeededRandom({ source: () => (calls++ < 8 ? 1 - 2 ** -53 : 0) });
  };
  assert.ok(create().gumbel().sample() > 72);
  assert.ok(create().logistic().sample() > 72);
});

test('tiny weights', () => {
  const random = new SeededRandom(1);
  const count = 10_000;
  for (const [weights, chosen] of [
    [[1e-310, 1e-310], 1],
    [[5e-324, 5e-324], 1],
    [[1, 1e-310, 1e-310], 2],
    // Too far apart for a common scale.
    [[1e300, 1e-310, 1e-310], 2],
    [[Number.MAX_VALUE, 5e-324, 5e-324], 2],
  ]) {
    const list = weights.map((_, index) => index);
    let last = 0;
    for (let i = 0; i < count; i++) {
      const result = random.choose(list, chosen, { weights });
      if (result[chosen - 1] === list.length - 1) last++;
    }
    // Five standard deviations.
    assert.ok(Math.abs(last - count / 2) < 250, `${weights}: ${last}`);
  }
});

test('the scale of the weights does not matter', () => {
  const list = Array.from({ length: 50 }, (_, index) => index);
  const choose = (scale) => new SeededRandom(1).choose(
    list, 20, { weights: list.map((index) => (index + 1) * scale) });
  const expected = choose(1);
  for (const scale of [2 ** -1074, 2 ** -500, 2 ** 500, 2 ** 900]) {
    assert.deepStrictEqual(choose(scale), expected);
  }
});
