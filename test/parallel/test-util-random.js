// Flags: --experimental-random --expose-internals
'use strict';

require('../common');
const assert = require('node:assert');
const { test } = require('node:test');
const { Sampler, SeededRandom } = require('node:util/random');
const { internalBinding } = require('internal/test/binding');
const binding = internalBinding('random');

// Name, arguments, expected mean, expected variance.
const distributions = [
  ['uniform', [-3, 7], 2, 100 / 12],
  ['int', [-5, 12], 3.5, (18 ** 2 - 1) / 12],
  ['int', [0, 2 ** 40], 2 ** 39, 2 ** 80 / 12],
  ['normal', [2, 3], 2, 9],
  ['logNormal', [0, 0.5], Math.exp(0.125),
   (Math.exp(0.25) - 1) * Math.exp(0.25)],
  ['exponential', [2], 0.5, 0.25],
  ['pareto', [1, 6], 6 / 5, 6 / (25 * 4)],
  ['weibull', [1, 2], Math.sqrt(Math.PI) / 2, 1 - Math.PI / 4],
  ['logistic', [1, 2], 1, 4 * Math.PI ** 2 / 3],
  ['laplace', [1, 2], 1, 8],
  ['gumbel', [0, 1], 0.5772156649015329, Math.PI ** 2 / 6],
  ['rayleigh', [1], Math.sqrt(Math.PI / 2), 2 - Math.PI / 2],
  ['triangular', [0, 4, 1], 5 / 3, 13 / 18],
  ['irwinHall', [3], 1.5, 0.25],
  ['irwinHall', [2.5], 1.25, 2.25 / 12],
  ['bates', [4], 0.5, 1 / 48],
  ['bernoulli', [0.3], 0.3, 0.21],
  ['geometric', [0.2], 4, 20],
  ['gamma', [0.5, 2], 1, 2],
  ['gamma', [7, 2], 14, 28],
  ['chiSquared', [5], 5, 10],
  ['beta', [2, 3], 0.4, 0.04],
  ['studentT', [12], 0, 1.2],
  ['fisherF', [6, 20], 20 / 18, 2 * 400 * 24 / (6 * 324 * 16)],
  ['poisson', [3], 3, 3],
  ['poisson', [100], 100, 100],
  ['binomial', [20, 0.7], 14, 4.2],
  ['binomial', [1000, 0.4], 400, 240],
  ['negativeBinomial', [5, 0.4], 7.5, 18.75],
  ['vonMises', [0.5, 50], 0.5, 0.0202],
  ['hypergeometric', [50, 20, 10], 4, 4 * 0.6 * 40 / 49],
  ['hypergeometric', [2 ** 31, 2 ** 30, 2 ** 30], 2 ** 29, 2 ** 27],
  ['empirical', [[1, 2, 6]], 3, 14 / 3],
  ['empirical', [[6, 1, 2], { interpolate: true }], 2.75, 109 / 48],
  ['empirical', [[1, 2, 6], { weights: [2, 1, 1] }], 2.5, 4.25],
  ['zipf', [100_000, 0.5], 33_401.5, 8.8996e8],
  ['zipf', [3, 1], 18 / 11, 6 / (11 / 6) - (18 / 11) ** 2],
  ['weighted', [[1, 0, 3]], 1.5, 0.75],
];

for (const [name, args, mean, variance] of distributions) {
  test(`${name}(${JSON.stringify(args)})`, () => {
    const count = 200_000;
    const values = new SeededRandom(42)[name](...args).fill(new Float64Array(count));
    let sum = 0;
    for (const value of values) sum += value;
    const actualMean = sum / count;
    let squares = 0;
    for (const value of values) squares += (value - actualMean) ** 2;
    // The seed is fixed, so this either always passes or always fails.
    assert.ok(Math.abs(actualMean - mean) < 5 * Math.sqrt(variance / count),
              `mean ${actualMean}, expected ${mean}`);
    assert.ok(Math.abs(squares / count / variance - 1) < 0.05,
              `variance ${squares / count}, expected ${variance}`);

    // sample() and any pattern of fill() calls produce the same sequence.
    const a = new SeededRandom(42)[name](...args);
    const b = new SeededRandom(42)[name](...args);
    const mixed = new Float64Array(3000);
    let offset = 0;
    for (const size of [0, 1, 7, 65, 16, 300, 1000, 3, 1608]) {
      a.fill(mixed.subarray(offset, offset += size));
    }
    assert.strictEqual(offset, mixed.length);
    assert.deepStrictEqual(mixed, values.slice(0, offset));
    for (let i = 0; i < offset; i++) assert.strictEqual(b.sample(), values[i]);
  });
}

test('the output does not depend on the instruction set', () => {
  const table = new Float64Array([0.5, 1, 1, 0]);
  const parameters = {
    kUniform: [0, 1, 0], kInt: [1, 6, 0], kTriangular: [0, 4, 1],
    kBernoulli: [0.3, 0, 0], kGeometric: [0.2, 0, 0], kBinomial: [90, 0.4, 0],
    kNegativeBinomial: [30, 0.4, 0], kPoisson: [40, 0, 0], kZipf: [100, 1, 0],
  };
  const { kBlockSize, kIsa, kStateSize } = binding;
  const other = ['kBlockSize', 'kByteGroupSize', 'kIsa', 'kMaxTableSize',
                 'kMaxZipfTableSize', 'kSourceSize', 'kStateSize',
                 'kZipfStripCount',
                 // These have no kernel of their own.
                 'kHypergeometric', 'kMultinomial'];
  for (const [name, kind] of Object.entries(binding)) {
    if (typeof kind !== 'number' || other.includes(name)) continue;
    const results = [];
    for (let isa = 0; isa <= kIsa; isa++) {
      const state = new Uint8Array(kStateSize);
      binding.init(state, kind, 7n, 0, ...(parameters[name] ?? [2, 3, 0]));
      const out = new Float64Array(kBlockSize * 1024);
      binding.fillWithIsa(state, table, out, 0, out.length, isa);
      results.push(out);
    }
    for (const result of results) {
      assert.deepStrictEqual(result, results[0], name);
    }
  }
});

test('ziggurat tails', () => {
  // The values beyond the last layers, and those just before them, which use
  // different code.
  const n = 8_000_000;
  const values = new Float64Array(n);
  for (const [name, limits, probabilities] of [
    ['normal', [3.9, 4.03884984610950, 4.3],
     [4.8096e-5, 2.6857e-5, 8.5399e-6]],
    ['exponential', [9, 9.25616454426554, 10],
     [Math.exp(-9), Math.exp(-9.25616454426554), Math.exp(-10)]],
  ]) {
    new SeededRandom(1)[name]().fill(values);
    const sides = name === 'normal' ? [1, -1] : [1];
    for (const sign of sides) {
      const counts = [0, 0, 0];
      for (let i = 0; i < n; i++) {
        const value = sign * values[i];
        if (value <= limits[0]) continue;
        for (let j = 0; j < 3; j++) counts[j] += value > limits[j];
      }
      for (let j = 0; j < 3; j++) {
        const expected = n * probabilities[j];
        assert.ok(Math.abs(counts[j] - expected) < 5 * Math.sqrt(expected),
                  `${name}: ${counts[j]} instead of ${expected}`);
      }
    }
  }
});

test('Zipf distributions with many ranks', () => {
  const { init, fillWithIsa, kIsa, kMaxZipfTableSize, kStateSize, kZipf,
          tabulate } = binding;

  for (const [count, exponent] of [
    [kMaxZipfTableSize + 1, 1], [1e6, 0], [1e6 + 1, 0.5], [2 ** 32, 1.1],
    [2 ** 50 - 1, 0.3], [2 ** 50, 0], [2 ** 40, 20], [2 ** 40, 100],
  ]) {
    let expected;
    for (let isa = 0; isa <= kIsa; isa++) {
      const state = new Uint8Array(kStateSize);
      init(state, kZipf, 7n, 0, count, exponent, 0);
      const table = tabulate(state);
      assert.ok(table.length < 2 * 6000);
      const values = new Float64Array(16 * 4096);
      fillWithIsa(state, table, values, 0, values.length, isa);
      expected ??= values;
      assert.deepStrictEqual(values, expected);
    }
    for (const value of expected) {
      if (!Number.isInteger(value) || value < 1 || value > count) {
        assert.fail(`${value} is not a rank from 1 to ${count}`);
      }
    }
  }

  // Compare with the exact probabilities, in particular where the width of the
  // strips changes and at the end.
  const count = kMaxZipfTableSize + 100;
  const n = 4_000_000;
  const values = new SeededRandom(1).zipf(count, 0.5).fill(new Float64Array(n));
  let total = 0;
  for (let k = 1; k <= count; k++) total += k ** -0.5;
  const limits = [0, 1, 127, 128, 255, 256, 257, 258, 511, 512, 515, 516,
                  1024, 32768, 65535, 65536, count - 50, count];
  const observed = new Array(limits.length).fill(0);
  for (const value of values) {
    observed[limits.findIndex((limit) => value <= limit)]++;
  }
  for (let i = 1; i < limits.length; i++) {
    let p = 0;
    for (let k = limits[i - 1] + 1; k <= limits[i]; k++) p += k ** -0.5 / total;
    const deviation = Math.sqrt(n * p * (1 - p));
    assert.ok(Math.abs(observed[i] - n * p) < 5 * deviation,
              `ranks up to ${limits[i]}: ${observed[i]} instead of ${n * p}`);
  }

  // Sources that always return the same value do not lead to endless
  // rejections.
  for (const value of [0, 0.5, 1 - 2 ** -53]) {
    const sampler = new SeededRandom({ source: () => value }).zipf(1e9, 1.1);
    for (const rank of sampler.fill(new Float64Array(20_000))) {
      assert.ok(rank >= 1 && rank <= 1e9);
    }
  }
});

test('alias tables', () => {
  const { fill, init, kMaxTableSize, kStateSize, tabulate } = binding;
  const create = (kind, a, b) => {
    const state = new Uint8Array(kStateSize);
    init(state, kind, 1n, 0, a, b, 0);
    return { state, table: tabulate(state) };
  };

  // Binomial(2, p), including the probabilities that are mirrored.
  for (const p of [0, 0.25, 0.75, 1]) {
    const { state, table } = create(binding.kBinomial, 2, p);
    const values = new Float64Array(160_000);
    fill(state, table, values, 0, values.length);
    const counts = [0, 0, 0];
    for (const value of values) counts[value]++;
    const expected = [(1 - p) ** 2, 2 * p * (1 - p), p ** 2];
    for (let i = 0; i < 3; i++) {
      assert.ok(Math.abs(counts[i] / values.length - expected[i]) < 0.006);
    }
  }

  // Tables that would be too large are not built. The sampler still works.
  for (const [kind, a, b] of [
    [binding.kPoisson, kMaxTableSize ** 2, 0],
    [binding.kPoisson, 2 ** 40, 0],
    [binding.kNegativeBinomial, 0.01, 0.0004],
  ]) {
    assert.strictEqual(create(kind, a, b).table, undefined);
  }
  for (const value of new SeededRandom(1).negativeBinomial(0.01, 0.0004)
         .fill(new Float64Array(20_000))) {
    assert.ok(Number.isInteger(value) && value >= 0);
  }
});

test('seeds', () => {
  assert.strictEqual(new SeededRandom(5).seed, 5n);
  assert.strictEqual(new SeededRandom(5).random(), new SeededRandom(5n).random());
  assert.notStrictEqual(new SeededRandom(5).random(), new SeededRandom(6).random());
  assert.notStrictEqual(new SeededRandom().seed, new SeededRandom().seed);
  const { seed } = new SeededRandom();
  assert.strictEqual(new SeededRandom(seed).random(), new SeededRandom(seed).random());
  for (const seed of [null, true, Symbol('1')]) {
    assert.throws(() => new SeededRandom(seed), { code: 'ERR_INVALID_ARG_TYPE' });
  }
  for (const seed of [-1, 1.5, 2 ** 53, -1n, 2n ** 64n]) {
    assert.throws(() => new SeededRandom(seed), { code: 'ERR_OUT_OF_RANGE' });
  }
});

test('string seeds', () => {
  // These must never change.
  assert.strictEqual(new SeededRandom('').seed, 17665956581633026203n);
  assert.strictEqual(new SeededRandom('node').seed, 14181372885386484911n);
  assert.strictEqual(new SeededRandom('\u{1f600}\ud800').seed, 3537868832757727579n);
  const { seed } = new SeededRandom('node');
  assert.strictEqual(new SeededRandom('node').random(), new SeededRandom(seed).random());
  assert.notStrictEqual(new SeededRandom('1').seed, new SeededRandom(1).seed);
  // The result does not depend on the representation of the string.
  const flat = 'a'.repeat(100);
  const sliced = `\u{1f600}${flat}`.slice(2);
  assert.strictEqual(new SeededRandom(sliced).seed, new SeededRandom(flat).seed);
});

test('pick()', () => {
  const random = new SeededRandom(1);
  assert.strictEqual(random.pick([]), undefined);
  assert.strictEqual(random.pick(['a']), 'a');
  const counts = { a: 0, b: 0, c: 0 };
  for (let i = 0; i < 30_000; i++) counts[random.pick(['a', 'b', 'c'])]++;
  for (const count of Object.values(counts)) {
    assert.ok(Math.abs(count - 10_000) < 400);
  }
  assert.throws(() => random.pick('abc'), { code: 'ERR_INVALID_ARG_TYPE' });
});

test('bates() and irwinHall() edge cases', () => {
  const random = new SeededRandom(1);
  assert.strictEqual(random.irwinHall(0).sample(), 0);
  const value = random.bates(0).sample();
  assert.ok(value > 0 && value < 1);
  for (const count of [-1, NaN, 2 ** 17]) {
    assert.throws(() => random.bates(count), { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => random.irwinHall(count), { code: 'ERR_OUT_OF_RANGE' });
  }
});

test('samplers are independent of each other', () => {
  const a = new SeededRandom(1);
  const b = new SeededRandom(1);
  const [a1, a2] = [a.normal(), a.normal()];
  const [b1, b2] = [b.normal(), b.normal()];
  const expected = [a1.sample(), a1.sample(), a2.sample(), a2.sample()];
  assert.notStrictEqual(expected[0], expected[2]);
  const actual = [b2.sample(), b1.sample(), b2.sample(), b1.sample()];
  assert.deepStrictEqual(
    [actual[1], actual[3], actual[0], actual[2]], expected);
});

test('ranges and edge cases', () => {
  const random = new SeededRandom(3);
  const max = Number.MAX_SAFE_INTEGER;
  for (const value of random.int(max - 1, max).fill(new Float64Array(100))) {
    assert.ok(value === max - 1 || value === max);
  }
  assert.strictEqual(random.int(4, 4).sample(), 4);
  // Rounding must not produce the excluded upper bound.
  for (const [low, high] of [[1, 1 + 2 ** -52], [-1 - 2 ** -52, -1]]) {
    for (const value of random.uniform(low, high).fill(new Float64Array(999))) {
      assert.strictEqual(value, low);
    }
  }
  assert.strictEqual(random.poisson(0).sample(), 0);
  assert.strictEqual(random.geometric(1).sample(), 0);
  assert.strictEqual(random.binomial(0, 0.5).sample(), 0);
  assert.strictEqual(random.binomial(9, 0).sample(), 0);
  assert.strictEqual(random.binomial(9, 1).sample(), 9);
  assert.strictEqual(random.bernoulli(0).sample(), 0);
  assert.strictEqual(random.bernoulli(1).sample(), 1);
  assert.strictEqual(random.weighted([0, 5, 0]).sample(), 1);
  for (const value of random.beta(1e-5, 1e-5).fill(new Float64Array(999))) {
    assert.ok(value >= 0 && value <= 1);
  }
  const items = Array.from({ length: 50 }, (_, i) => i);
  const shuffled = random.shuffle([...items]);
  assert.notDeepStrictEqual(shuffled, items);
  assert.deepStrictEqual(shuffled.sort((x, y) => x - y), items);
});

test('invalid arguments', () => {
  const random = new SeededRandom(1);
  assert.throws(() => new Sampler(), { code: 'ERR_ILLEGAL_CONSTRUCTOR' });
  assert.throws(() => random.normal().fill([]),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => random.weighted([]), { code: 'ERR_INVALID_ARG_VALUE' });
  for (const f of [
    () => random.uniform(1, 1),
    () => random.uniform(-Number.MAX_VALUE, Number.MAX_VALUE),
    () => random.int(2, 1),
    () => random.int(Number.MIN_SAFE_INTEGER, Number.MAX_SAFE_INTEGER),
    () => random.normal(NaN),
    () => random.normal(0, -1),
    () => random.exponential(0),
    () => random.bernoulli(1.1),
    () => random.geometric(0),
    () => random.triangular(0, 1, 2),
    () => random.weighted([0, 0]),
    () => random.weighted([1, -1]),
    () => random.zipf(0),
  ]) {
    assert.throws(f, { code: 'ERR_OUT_OF_RANGE' });
  }
});
