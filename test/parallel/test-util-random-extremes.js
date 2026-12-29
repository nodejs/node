// Flags: --experimental-random --expose-internals
'use strict';

// Parameters that are close to the limits.

require('../common');
const assert = require('node:assert');
const { test } = require('node:test');
const { internalBinding } = require('internal/test/binding');
const { SeededRandom } = require('node:util/random');

function generate(name, parameters, n = 100_000) {
  return new SeededRandom(42)[name](...parameters).fill(new Float64Array(n));
}

function share(values, predicate) {
  let count = 0;
  for (const value of values) if (predicate(value)) count++;
  return count / values.length;
}

test('large means have the correct variance', () => {
  const n = 1_000_000;
  for (const [name, parameters, mean, variance] of [
    ['poisson', [2 ** 28], 2 ** 28, 2 ** 28],
    ['poisson', [2 ** 44], 2 ** 44, 2 ** 44],
    ['poisson', [2 ** 50], 2 ** 50, 2 ** 50],
    ['binomial', [2 ** 29, 0.5], 2 ** 28, 2 ** 27],
    ['binomial', [2 ** 50, 0.5], 2 ** 49, 2 ** 48],
    ['binomial', [2 ** 50, 0.75], 0.75 * 2 ** 50, 0.1875 * 2 ** 50],
    // The mean is small, but the number of trials is not.
    ['binomial', [2 ** 50, 2 ** -44], 64, 64],
    ['binomial', [2 ** 50, 1 - 2 ** -44], 2 ** 50 - 64, 64],
  ]) {
    let sum = 0;
    let squares = 0;
    for (const value of generate(name, parameters, n)) {
      sum += value - mean;
      squares += (value - mean) ** 2;
    }
    const label = `${name}(${parameters})`;
    assert.ok(Math.abs(sum / n) < 0.005 * Math.sqrt(variance), label);
    assert.ok(Math.abs(squares / n / variance - 1) < 0.008,
              `${label}: ${squares / n / variance}`);
  }
});

test('ratios of tiny values', () => {
  for (const [freedom1, freedom2, zeros] of [
    [0.001, 0.001, 0.35], [1e-10, 1e-10, 0.5], [5e-324, 5e-324, 0.5],
    // Three times as likely to be zero.
    [1e-320, 3e-320, 0.75], [1e-310, 1, 1], [1, 1e-310, 0],
    [1.7e308, 0.3, 0],
  ]) {
    const values = generate('fisherF', [freedom1, freedom2]);
    assert.strictEqual(share(values, (x) => !(x >= 0)), 0);
    const actual = share(values, (x) => x === 0);
    assert.ok(Math.abs(actual - zeros) < 0.01, `${freedom1}: ${actual}`);
  }
  for (const freedom of [5e-324, 1e-300, 0.001]) {
    const values = generate('studentT', [freedom]);
    assert.strictEqual(share(values, Number.isNaN), 0);
    // The probability of an overflow.
    const expected = freedom === 0.001 ? 0.489 : 1;
    const actual = share(values, (x) => !Number.isFinite(x));
    assert.ok(Math.abs(actual - expected) < 0.01, `${freedom}: ${actual}`);
  }
});

test('negative binomial distributions with huge means', () => {
  for (const parameters of [[0.001, 1e-310], [5, 1e-310], [5, 1e-200],
                            [1e300, 0.5], [1, 5e-324]]) {
    const values = generate('negativeBinomial', parameters, 1000);
    assert.strictEqual(share(values, (x) => !(x >= 0)), 0);
  }
});

test('large and small ranges', () => {
  for (const [min, max] of [[0, 1e200], [0, 1e-200], [-8e307, 8e307]]) {
    let sum = 0;
    for (const value of generate('triangular', [min, max])) {
      assert.ok(value >= min && value <= max);
      sum += (value / (max - min)) / 100_000;
    }
    assert.ok(Math.abs(sum - (min < 0 ? 0 : 0.5)) < 0.005, `${sum}`);
  }
});

test('large angles', () => {
  for (const concentration of [0, 2, 1e7]) {
    for (const mean of [1e6, 1e18, -1.7e308]) {
      const values = generate('vonMises', [mean, concentration]);
      assert.strictEqual(share(values, (x) => !(Math.abs(x) <= Math.PI)), 0);
      assert.ok(new Set(values).size > 90_000);
    }
  }
});

test('large results', () => {
  for (const value of generate('beta', [1e308, 1e308], 100)) {
    assert.ok(Math.abs(value - 0.5) < 1e-10);
  }
  for (const mu of [709, 709.4, 709.78]) {
    const value = generate('logNormal', [mu, 0], 1)[0];
    assert.ok(Math.abs(value / Math.exp(mu) - 1) < 1e-14);
  }
  assert.strictEqual(generate('logNormal', [709.8, 0], 1)[0], Infinity);
});

test('small shapes do not underflow', () => {
  // The probability of a value in the middle is close to shape * log(99).
  const n = 1_000_000;
  for (const [shape, tolerance] of [[1e-3, 0.05], [1e-4, 0.2]]) {
    const expected = shape * Math.log(99);
    const isMiddle = (x) => x > 0.01 && x < 0.99;
    const beta = share(generate('beta', [shape, shape], n), isMiddle);
    assert.ok(Math.abs(beta / expected - 1) < tolerance, `${beta}`);
    // Both values of a pair are in the middle, or none.
    const pairs = generate('dirichlet', [[shape, shape]], 2 * n);
    const dirichlet = share(pairs, isMiddle);
    assert.ok(Math.abs(dirichlet / expected - 1) < tolerance, `${dirichlet}`);
  }
  // Only the ratio matters.
  for (const [a, b] of [[1e-300, 3e-300], [1e-309, 3e-309], [5e-324, 1.5e-323]]) {
    const beta = share(generate('beta', [a, b]), (x) => x === 1);
    assert.ok(Math.abs(beta - 0.25) < 0.008, `${beta}`);
    const rows = generate('dirichlet', [[a, b]]);
    const first = share(rows.filter((_, i) => i % 2 === 0), (x) => x === 1);
    assert.ok(Math.abs(first - 0.25) < 0.011, `${first}`);
  }
  // More categories than are processed at once.
  const random = new SeededRandom(1);
  const row = random.dirichlet(new Array(19).fill(0.1)).sample();
  assert.ok(Math.abs(row.reduce((a, b) => a + b) - 1) < 1e-12);
  assert.ok(row.every((x) => x > 0));
  // The smallest gamma values that are possible, with and without logarithms.
  // Eight values are used at once. Out of eight groups of these, four belong to
  // the exponential values. The others must not lead to endless rejections.
  for (const shape of [0.124, 0.125]) {
    let calls = 0;
    const source = () => {
      const group = Math.floor(calls++ / 8) % 8;
      return [3, 4, 6, 7].includes(group) ? 0 : 0.5;
    };
    const random = new SeededRandom({ source });
    const value = random.gamma(shape).sample();
    assert.ok(value > 0 && value < 1e-250, `${value}`);
    const row = random.dirichlet([shape, shape]).sample();
    assert.deepStrictEqual([...row], [0.5, 0.5]);
  }
});

test('multinomial() with a tiny rest', () => {
  const rounds = 100_000;
  const trials = 2 ** 50;
  for (const tiny of [3e-16, 1e-16]) {
    for (const weights of [[1, tiny], [tiny, 1], [1, tiny, 0]]) {
      const index = weights.indexOf(tiny);
      const sampler = new SeededRandom(1).multinomial(trials, weights);
      let sum = 0;
      for (let i = 0; i < rounds; i++) sum += sampler.sample()[index];
      const expected = trials * tiny;
      assert.ok(Math.abs(sum / rounds - expected) <
                5 * Math.sqrt(expected / rounds), `${weights}: ${sum / rounds}`);
    }
  }
});

test('uniform() with few possible values', () => {
  const n = 100_000;
  for (const [min, step, count] of [[1e16, 2, 2], [1, 2 ** -52, 4], [1, 2 ** -52, 1],
                                    [-1 - 2 ** -51, 2 ** -52, 2]]) {
    const counts = new Array(count).fill(0);
    for (const value of generate('uniform', [min, min + count * step], n)) {
      counts[(value - min) / step]++;
    }
    assert.strictEqual(counts.length, count);
    for (const actual of counts) {
      assert.ok(Math.abs(actual - n / count) <= 5 * Math.sqrt(n / count),
                `${min}: ${counts}`);
    }
  }
});

test('scales that make up for an overflow or underflow', () => {
  const isInfinite = (x) => x === Infinity;
  const isZero = (x) => x === 0;
  for (const [name, parameters, predicate, expected] of [
    ['pareto', [1e-300, 0.01], isInfinite, 0],
    ['weibull', [1e-300, 0.01], isInfinite, 0],
    ['weibull', [1e300, 0.01], isZero, 0],
    ['fisherF', [4, 1.7e308], isInfinite, 0],
    ['fisherF', [1.7e308, 4], isZero, 0],
    // exp(-0.001 * log(1e300 / 5e-324)) of the values are below 5e-324.
    ['gamma', [1e-3, 1e300], isZero, 0.238],
    ['exponential', [1e-309], isInfinite, 0.835],
    ['geometric', [1e-309], isInfinite, 0.835],
  ]) {
    const actual = share(generate(name, parameters), predicate);
    assert.ok(Math.abs(actual - expected) < 0.007,
              `${name}(${parameters}): ${actual}`);
  }
});

test('the instruction set makes no difference', () => {
  const { fillWithIsa, init, kIsa, kStateSize, ...binding } =
    internalBinding('random');
  for (const [kind, ...parameters] of [
    // From 2 ** 51 to 2 ** 52, where doubles have a single fractional bit.
    ['kGeometric', 3e-16, 0, 0],
    ['kPoisson', 2 ** 50, 0, 0],
    ['kBinomial', 2 ** 50, 0.3, 0],
    ['kBinomial', 2 ** 50, 1e-14, 0],
    ['kNegativeBinomial', 0.5, 1e-12, 0],
    ['kStudentT', 0.01, 0, 0],
    ['kFisherF', 0.01, 5, 0],
    ['kBeta', 1e308, 1e307, 0],
    ['kBeta', 1e-3, 1e-4, 0],
    ['kGamma', 1e-3, 1e300, 0],
    ['kLogGamma', 1e-3, 0, 0],
    ['kPareto', 1e-300, 0.01, 0],
    ['kExponential', 1e-309, 0, 0],
    ['kLogNormal', 709, 1, 0],
    ['kZipf', 2 ** 50, 0.5, 0],
  ]) {
    let expected;
    for (let isa = 0; isa <= kIsa; isa++) {
      const state = new Uint8Array(kStateSize);
      init(state, binding[kind], 7n, 0, ...parameters);
      const values = new Float64Array(16 * 1024);
      fillWithIsa(state, undefined, values, 0, values.length, isa);
      expected ??= values;
      assert.deepStrictEqual(values, expected);
    }
    if (kind === 'kGeometric') assert.ok(expected.every(Number.isInteger));
  }
});

test('empirical() with differences that overflow', () => {
  const random = new SeededRandom(1);
  assert.throws(
    () => random.empirical([1e308, -1e308], { interpolate: true }),
    { code: 'ERR_OUT_OF_RANGE' });
  for (const [data, options] of [
    [[-1e308, 1e308], {}],
    [[-1.7e308, 0, 1.7e308], { interpolate: true }],
  ]) {
    const values = random.empirical(data, options).fill(new Float64Array(1000));
    assert.ok(values.every(Number.isFinite));
  }
});
