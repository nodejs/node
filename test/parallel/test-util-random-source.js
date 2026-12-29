// Flags: --experimental-random
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { test } = require('node:test');
const { SeededRandom } = require('node:util/random');

function createSource(seed) {
  const random = new SeededRandom(seed);
  return () => random.random();
}

// Name, arguments, expected mean, expected variance.
for (const [name, args, mean, variance] of [
  ['uniform', [], 0.5, 1 / 12],
  ['int', [1, 100], 50.5, 9999 / 12],
  ['int', [0, 2 ** 40], 2 ** 39, 2 ** 80 / 12],
  ['normal', [2, 3], 2, 9],
  ['laplace', [1, 2], 1, 8],
  ['gamma', [0.5, 2], 1, 2],
  ['beta', [2, 3], 0.4, 0.04],
  ['bates', [4], 0.5, 1 / 48],
  ['poisson', [100], 100, 100],
  ['binomial', [1000, 0.4], 400, 240],
  ['zipf', [3, 1], 18 / 11, 6 / (11 / 6) - (18 / 11) ** 2],
  ['zipf', [100_000, 0], 50_000.5, (1e10 - 1) / 12],
  ['weighted', [[1, 0, 3]], 1.5, 0.75],
]) {
  test(`${name}(${args.join(', ')})`, () => {
    const count = 100_000;
    const create = () => new SeededRandom({ source: createSource(5) })[name](...args);
    const values = create().fill(new Float64Array(count));
    const actualMean = values.reduce((sum, value) => sum + value, 0) / count;
    const actualVariance = values.reduce(
      (sum, value) => sum + (value - actualMean) ** 2, 0) / count;
    assert.ok(Math.abs(actualMean - mean) < 5 * Math.sqrt(variance / count),
              `mean ${actualMean}, expected ${mean}`);
    assert.ok(Math.abs(actualVariance / variance - 1) < 0.05,
              `variance ${actualVariance}, expected ${variance}`);

    // sample() and fill() produce the same sequence.
    const a = create();
    const b = create();
    const mixed = new Float64Array(2000);
    a.fill(mixed.subarray(0, 5));
    a.fill(mixed.subarray(5, 1105));
    a.fill(mixed.subarray(1105));
    assert.deepStrictEqual(mixed, values.slice(0, mixed.length));
    for (const value of mixed) assert.strictEqual(b.sample(), value);
  });
}

test('the source provides all of the randomness', () => {
  const random = new SeededRandom({ source: () => 0.25 });
  assert.strictEqual(random.seed, undefined);
  assert.strictEqual(random.random(), 0.25);
  assert.strictEqual(random.uniform(0, 8).sample(), 2);
  // Constant sources must not cause endless rejections.
  assert.strictEqual(random.int(1, 100).sample(), 26);
  assert.strictEqual(random.pick(['a', 'b', 'c', 'd']), 'b');
  assert.strictEqual(random.irwinHall(3).sample(), 0.75);
  assert.strictEqual(new SeededRandom({ source: () => 0 }).int(1, 6).sample(), 1);
  const largest = 1 - 2 ** -53;
  assert.strictEqual(
    new SeededRandom({ source: () => largest }).int(1, 6).sample(), 6);
});

test('constant sources do not cause endless rejections', () => {
  for (const value of [0, 2 ** -53, 0.1, 0.25, 0.5, 0.75, 0.9, 1 - 2 ** -53]) {
    const random = new SeededRandom({ source: () => value });
    for (const [name, ...args] of [
      ['int', 0, 2 ** 33], ['int', 0, 2 ** 53 - 1], ['normal'], ['exponential'],
      ['geometric', 0.1], ['gamma', 0.5], ['gamma', 3], ['chiSquared', 1],
      ['beta', 0.5, 0.5], ['beta', 2, 3], ['studentT', 1], ['studentT', 3],
      ['fisherF', 1, 1], ['fisherF', 3, 4], ['poisson', 3], ['poisson', 50],
      ['poisson', 1e12], ['binomial', 10, 0.3], ['binomial', 1000, 0.3],
      ['binomial', 1e12, 0.7], ['negativeBinomial', 3, 0.1],
      ['negativeBinomial', 100, 0.01], ['zipf', 10], ['zipf', 1e6, 1.2],
      ['hypergeometric', 50, 20, 10], ['vonMises'], ['vonMises', 0, 100],
      ['multinomial', 1000, [1, 2, 3]], ['dirichlet', [0.5, 2]],
      ['dirichlet', [0.01, 0.01]], ['weighted', [1, 2, 3]],
    ]) {
      const sampler = random[name](...args);
      const values = sampler.fill(new Float64Array(96 * (sampler.size ?? 1)));
      assert.ok(!values.some(Number.isNaN), `${name}(${args}): ${value}`);
    }
  }
  // The most likely values.
  const random = new SeededRandom({ source: () => 0 });
  assert.strictEqual(random.poisson(50.5).sample(), 50);
  assert.strictEqual(random.binomial(1000, 0.3).sample(), 300);
  assert.strictEqual(random.binomial(1000, 0.7).sample(), 700);
});

test('large integers use two values', () => {
  for (const max of [2 ** 32, 2 ** 33, 3 * 2 ** 40 + 1, 2 ** 53 - 1]) {
    const inputs = [];
    const generate = createSource(1);
    const random = new SeededRandom({
      source() {
        const value = generate();
        inputs.push(BigInt(value * 2 ** 53));
        return value;
      },
    });
    const values = random.int(0, max).fill(new Float64Array(64));
    for (let i = 0; i < values.length; i++) {
      // Eight values are used at once.
      const position = 16 * Math.floor(i / 8) + i % 8;
      const fraction = inputs[position] << 53n | inputs[position + 8];
      const expected = fraction * (BigInt(max) + 1n) >> 106n;
      assert.strictEqual(values[i], Number(expected));
    }
  }
});

test('tiny probabilities', () => {
  // These are far too small to wait for. Instead, the source always provides the
  // 52 bits that make the unlikely result possible. Those that follow decide.
  const create = (start) => {
    const uniform = new SeededRandom(1);
    let calls = 0;
    return new SeededRandom({
      source: () => (calls++ % 16 < 8 ? start : uniform.random()),
    });
  };
  const n = 100_000;
  const p = 1e-17;
  const expected = p * 2 ** 52;
  const third = Math.floor(2 ** 52 / 3) / 2 ** 52;
  for (const [start, unlikely, getSampler] of [
    [0, 1, (random) => random.bernoulli(p)],
    [0.5, 1, (random) => random.weighted([1, p])],
    [0, 0, (random) => random.weighted([p, 1])],
    // The border between the indexes is not a multiple of 2 ** -52.
    [third, 1, (random) => random.weighted([0.5, p, 0.5])],
    [third, 7, (random) => random.empirical([5, 7, 9], { weights: [0.5, p, 0.5] })],
    [0, 1, (random) => random.poisson(p)],
    [0, 1, (random) => random.binomial(1, p)],
    [0, 1, (random) => random.binomial(1e6, p / 1e6)],
  ]) {
    const random = create(start);
    let count = 0;
    for (let i = 0; i < n; i += 16) {
      // Samplers can switch to another algorithm after the first 16 values.
      const values = getSampler(random).fill(new Float64Array(16));
      for (const value of values) if (value === unlikely) count++;
    }
    const deviation = Math.sqrt(expected * (1 - expected) / n);
    assert.ok(Math.abs(count / n - expected) < 5 * deviation,
              `${getSampler}: ${count / n}, ${expected}`);
  }
  const multinomial = create(0).multinomial(1, [p, 1]);
  let count = 0;
  for (let i = 0; i < n; i++) count += multinomial.sample()[0];
  assert.ok(Math.abs(count / n - expected) <
            5 * Math.sqrt(expected / n), `${count / n}`);
});

test('invalid sources', () => {
  for (const options of [{}, { source: 1 }, { source: null }, []]) {
    assert.throws(() => new SeededRandom(options), { code: 'ERR_INVALID_ARG_TYPE' });
  }
  for (const value of ['0.5', undefined, 1n]) {
    const random = new SeededRandom({ source: () => value });
    assert.throws(() => random.random(), { code: 'ERR_INVALID_RETURN_VALUE' });
  }
  for (const value of [1, -0.1, NaN, Infinity]) {
    const random = new SeededRandom({ source: () => value });
    assert.throws(() => random.random(), { code: 'ERR_OUT_OF_RANGE' });
  }
});

test('the source is called without a receiver or arguments', () => {
  const random = new SeededRandom({
    source: common.mustCallAtLeast(function(...args) {
      assert.strictEqual(this, undefined);
      assert.deepStrictEqual(args, []);
      return 0.5;
    }),
  });
  random.random();
});

test('exceptions', () => {
  const error = new Error('boom');
  let remaining = 0;
  const source = createSource(1);
  const random = new SeededRandom({
    source() {
      if (remaining-- === 0) throw error;
      return source();
    },
  });
  for (const sampler of [
    random.gamma(2), random.poisson(100), random.int(1, 6),
  ]) {
    // Fail at different points, including after the first buffer.
    for (const calls of [0, 1, 64, 100, 500]) {
      remaining = calls;
      assert.throws(() => sampler.fill(new Float64Array(5000)), error);
    }
    // Works again afterwards, and returns nothing that was made up.
    remaining = Infinity;
    for (const value of sampler.fill(new Float64Array(500))) {
      assert.ok(value > 0 && value < 1000);
    }
  }
  remaining = 0;
  const sampler = random.normal();
  assert.throws(() => sampler.sample(), error);
  remaining = 0;
  assert.throws(() => sampler.sample(), error);
});

test('sources that interfere', () => {
  // Detaches the array that is being filled.
  {
    const array = new Float64Array(4096);
    let calls = 0;
    const random = new SeededRandom({
      source() {
        if (++calls === 1000) array.buffer.transfer();
        return 0.5;
      },
    });
    random.uniform().fill(array);
    assert.strictEqual(array.length, 0);
  }
  // Shrinks it.
  {
    const buffer = new ArrayBuffer(4096 * 8, { maxByteLength: 4096 * 8 });
    const array = new Float64Array(buffer);
    let calls = 0;
    const random = new SeededRandom({
      source() {
        if (++calls === 1000) buffer.resize(800);
        return 0.5;
      },
    });
    random.uniform().fill(array);
    assert.strictEqual(array.length, 100);
  }
  // Uses the sampler that is calling it.
  {
    let depth = 0;
    const source = createSource(2);
    const random = new SeededRandom({
      source() {
        if (depth === 0) {
          depth++;
          const value = sampler.sample();
          depth--;
          if (!(value > 0)) throw new Error(`invalid value ${value}`);
        }
        return source();
      },
    });
    const sampler = random.gamma(2);
    for (let i = 0; i < 1000; i++) assert.ok(sampler.sample() > 0);
  }
  // Never stops doing that.
  {
    const random = new SeededRandom({ source: () => sampler.sample() });
    const sampler = random.uniform();
    assert.throws(() => sampler.sample(), RangeError);
  }
});

test('nothing is made up or lost after an exception', () => {
  const error = new Error('boom');
  // The first refill, and a later one.
  for (const failure of [1, 65, 100]) {
    let calls = 0;
    const random = new SeededRandom({
      source() {
        if (++calls === failure) throw error;
        return calls / 2 ** 20;
      },
    });
    const values = [];
    let errors = 0;
    while (values.length < 500) {
      try {
        values.push(random.random());
      } catch (err) {
        assert.strictEqual(err, error);
        errors++;
      }
    }
    assert.strictEqual(errors, 1);
    assert.ok(values.every((value) => value > 0));
    assert.strictEqual(new Set(values).size, values.length);
  }
});

test('sources that use the same sampler do not repeat values', () => {
  // Start at different points of a refill.
  for (const start of [0, 10, 64, 100, 1000]) {
    let calls = 0;
    let nested = false;
    const values = [];
    const random = new SeededRandom({
      source() {
        if (!nested && calls >= start) {
          nested = true;
          values.push(sampler.sample());
          nested = false;
        }
        return ++calls / 2 ** 30;
      },
    });
    const sampler = random.uniform();
    for (let i = 0; i < 3000; i++) values.push(sampler.sample());
    assert.ok(values.length > 3000);
    assert.strictEqual(new Set(values).size, values.length);
  }
});
