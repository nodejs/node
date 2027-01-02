// Flags: --experimental-random --expose-internals
'use strict';

// Compares the values with the exact cumulative distribution functions. The mean
// and the variance alone would not reveal that the shape is wrong. The seeds are
// fixed, so every test either always passes or always fails.

require('../common');
const assert = require('node:assert');
const { test } = require('node:test');
const { internalBinding } = require('internal/test/binding');
const { SeededRandom } = require('node:util/random');
const binding = internalBinding('random');

const { PI, abs, exp, expm1, floor, log, log1p, max, min, sqrt } = Math;

// The reference functions. They have nothing in common with the implementation.

function logGamma(x) {
  let shift = 0;
  for (; x < 15; x++) shift += log(x);
  const z = 1 / (x * x);
  return (x - 0.5) * log(x) - x + 0.5 * log(2 * PI) - shift +
    (1 / 12 - z * (1 / 360 - z * (1 / 1260 - z / 1680))) / x;
}

// The regularized incomplete gamma function P(a, x), or 1 - P(a, x).
function gammaCdf(a, x, upper = false) {
  if (x <= 0) return upper ? 1 : 0;
  if (x === Infinity) return upper ? 0 : 1;
  const factor = exp(a * log(x) - x - logGamma(a));
  if (x < a + 1) {
    let term = 1 / a;
    let sum = term;
    for (let n = a + 1; term > sum * 1e-17; n++) sum += term *= x / n;
    return upper ? 1 - sum * factor : sum * factor;
  }
  let b = x + 1 - a;
  let c = Infinity;
  let d = 1 / b;
  let h = d;
  for (let i = 1, delta = 0; abs(delta - 1) > 1e-15; i++) {
    const an = -i * (i - a);
    b += 2;
    d = 1 / (an * d + b);
    c = b + an / c;
    delta = c * d;
    h *= delta;
  }
  return upper ? factor * h : 1 - factor * h;
}

// The regularized incomplete beta function for x = 1 / (1 + exp(-logit)). That
// is accurate for all x, including those that are too small for a double.
function betaCdf(a, b, logit) {
  const logX = logit > 0 ? -log1p(exp(-logit)) : logit - log1p(exp(logit));
  const x = exp(logX);
  if (x > (a + 1) / (a + b + 2)) return 1 - betaCdf(b, a, -logit);
  const factor = exp(a * logX + b * (logX - logit) +
    logGamma(a + b) - logGamma(a) - logGamma(b)) / a;
  let c = 1;
  let d = 1 / (1 - (a + b) * x / (a + 1));
  let h = d;
  for (let m = 1, delta = 0; abs(delta - 1) > 1e-15; m++) {
    const even = m * (b - m) * x / ((a + 2 * m - 1) * (a + 2 * m));
    d = 1 / (1 + even * d);
    c = 1 + even / c;
    h *= c * d;
    const odd = -(a + m) * (a + b + m) * x / ((a + 2 * m) * (a + 2 * m + 1));
    d = 1 / (1 + odd * d);
    c = 1 + odd / c;
    delta = c * d;
    h *= delta;
  }
  return factor * h;
}

function normalCdf(z) {
  const tail = 0.5 * gammaCdf(0.5, z * z / 2, true);
  return z > 0 ? 1 - tail : tail;
}

// For integers with a mean that is so large that the skew makes no difference.
function normalLimit(mean, variance) {
  return (k) => normalCdf((k - mean + 0.5) / sqrt(variance));
}

function studentCdf(freedom) {
  return (x) => {
    const logit = log(freedom) - 2 * log(abs(x));
    const tail = 0.5 * betaCdf(freedom / 2, 0.5, logit);
    return x > 0 ? 1 - tail : tail;
  };
}

function fisherCdf(a, b) {
  return (x) => (x <= 0 ? 0 : betaCdf(a / 2, b / 2, log(x) + log(a) - log(b)));
}

function poissonCdf(mean) {
  if (mean >= 2 ** 28 - 1) return normalLimit(mean, mean);
  return (k) => (k < 0 ? 0 : gammaCdf(k + 1, mean, true));
}

function binomialCdf(n, p) {
  if (n * p * (1 - p) >= 2 ** 26) return normalLimit(n * p, n * p * (1 - p));
  // The difference is less than p.
  if (p < 1e-12) return poissonCdf(n * p);
  if (1 - p < 1e-12) {
    const failures = poissonCdf(n * (1 - p));
    return (k) => 1 - failures(n - k - 1);
  }
  return (k) => {
    if (k < 0) return 0;
    return k >= n ? 1 : betaCdf(n - k, k + 1, log1p(-p) - log(p));
  };
}

function negativeBinomialCdf(successes, p) {
  // The difference is of the order of p.
  if (p < 1e-9) return (k) => gammaCdf(successes, k * p);
  return (k) => {
    if (k < 0) return 0;
    return k > 1e15 ? 1 : betaCdf(successes, k + 1, log(p) - log1p(-p));
  };
}

function zipfCdf(count, exponent) {
  const exact = [0];
  for (let k = 1; k <= 1000; k++) exact.push(exact[k - 1] + k ** -exponent);
  // The Euler-Maclaurin formula.
  const antiderivative = (x) => {
    const y = 1 - exponent;
    return (y === 0 ? log(x) : expm1(y * log(x)) / y) + x ** -exponent / 2 -
      exponent * x ** (-exponent - 1) / 12;
  };
  const sum = (k) => (k <= 1000 ? exact[max(k, 0)] :
    exact[1000] + antiderivative(k) - antiderivative(1000));
  const total = sum(count);
  return (k) => sum(min(k, count)) / total;
}

function hypergeometricCdf(population, successes, draws) {
  if (population > 1e6) {
    const p = successes / population;
    return normalLimit(draws * p, draws * p * (1 - p) *
      (population - draws) / (population - 1));
  }
  const logChoose = (n, k) =>
    logGamma(n + 1) - logGamma(k + 1) - logGamma(n - k + 1);
  const first = max(0, draws - population + successes);
  return (k) => {
    let sum = 0;
    for (let i = first; i <= min(k, successes, draws); i++) {
      sum += exp(logChoose(successes, i) - logChoose(population, draws) +
        logChoose(population - successes, draws - i));
    }
    return sum;
  };
}

// The sum of uniform values from 0 to each of the weights.
function uniformSumCdf(weights) {
  const largest = weights.reduce((a, b) => a + b);
  return (x) => {
    if (x >= largest) return 1;
    let sum = 0;
    for (let set = 0; set < 2 ** weights.length; set++) {
      let rest = x;
      let sign = 1;
      for (let i = 0; i < weights.length; i++) {
        if (set & (1 << i)) {
          rest -= weights[i];
          sign = -sign;
        }
      }
      sum += sign * max(rest, 0) ** weights.length;
    }
    for (let i = 0; i < weights.length; i++) sum /= weights[i] * (i + 1);
    return sum;
  };
}

function vonMisesCdf(mean, concentration) {
  const steps = 100_000;
  const range = min(PI, 12 / sqrt(concentration));
  const sums = new Float64Array(steps + 1);
  const density = (i) =>
    exp(-2 * concentration * Math.sin(range * (i / steps - 0.5)) ** 2);
  for (let i = 1; i <= steps; i++) {
    sums[i] = sums[i - 1] + density(i - 1) + density(i);
  }
  // Counts the turns, so that it can be used for any range.
  const unwrapped = (x) => {
    const turns = floor((x + PI) / (2 * PI));
    x -= turns * 2 * PI;
    const position = min(max((x / range + 1) / 2, 0), 1) * steps;
    const i = min(floor(position), steps - 1);
    const sum = sums[i] + (position - i) * (sums[i + 1] - sums[i]);
    return turns + sum / sums[steps];
  };
  return (x) => (x <= -PI ? 0 :
    unwrapped(min(x, PI) - mean) - unwrapped(-PI - mean));
}

function triangularCdf(low, high, mode) {
  return (x) => {
    if (x <= low) return 0;
    if (x >= high) return 1;
    return x < mode ?
      (x - low) / (high - low) * ((x - low) / (mode - low)) :
      1 - (high - x) / (high - low) * ((high - x) / (high - mode));
  };
}

const clamp = (x) => min(max(x, 0), 1);
const uniformCdf = (low, high) => (x) => clamp((x - low) / (high - low));
const integerCdf = (low, high) => (k) => clamp((k - low + 1) / (high - low + 1));
const laplaceCdf = (z) => (z < 0 ? exp(z) / 2 : 1 - exp(-z) / 2);
const logisticCdf = (z) => 1 / (1 + exp(-z));
const discreteCdf = (weights) => (k) => {
  let sum = 0;
  let total = 0;
  for (let i = 0; i < weights.length; i++) {
    total += weights[i];
    if (i <= k) sum += weights[i];
  }
  return sum / total;
};

// The doubles in ascending order.
const double = new Float64Array(1);
const bits = new BigInt64Array(double.buffer);
function toOrdinal(x) {
  double[0] = abs(x);
  return x < 0 ? -bits[0] : bits[0];
}

function fromOrdinal(i) {
  bits[0] = i < 0n ? -i : i;
  return i < 0n ? -double[0] : double[0];
}

// Limits that divide the values into about 100 groups of the same size, and
// smaller ones at both ends. Each is the first double with that probability.
function getLimits(cdf, isInteger) {
  const probabilities = [1e-4, 1e-3];
  for (let i = 1; i < 100; i++) probabilities.push(i / 100);
  probabilities.push(1 - 1e-3, 1 - 1e-4);
  const get = isInteger ? (x) => cdf(floor(x)) : cdf;
  const limits = [];
  let low = toOrdinal(-Number.MAX_VALUE);
  const end = toOrdinal(Number.MAX_VALUE);
  for (const probability of probabilities) {
    let high = end;
    while (low < high) {
      const middle = (low + high) >> 1n;
      if (get(fromOrdinal(middle)) >= probability) {
        high = middle;
      } else {
        low = middle + 1n;
      }
    }
    // Results that would be subnormal numbers can become zero.
    let limit = fromOrdinal(low);
    if (limit !== 0 && abs(limit) < 2 ** -1000) limit = 2 ** -1000;
    if (!(limit <= limits.at(-1)?.limit)) {
      limits.push({ limit, probability: get(limit) });
    }
  }
  return limits;
}

function check(values, limits, label) {
  const n = values.length;
  const counts = new Float64Array(limits.length + 1);
  for (const value of values) {
    let low = 0;
    let high = limits.length;
    while (low < high) {
      const middle = (low + high) >> 1;
      if (value <= limits[middle].limit) high = middle; else low = middle + 1;
    }
    if (Number.isNaN(value)) assert.fail(`${label}: NaN`);
    counts[low]++;
  }

  // Pearson's chi-squared test, and the Kolmogorov-Smirnov test for the limits.
  let statistic = 0;
  let groups = 0;
  let distance = 0;
  let previous = 0;
  let count = 0;
  let total = 0;
  for (let i = 0; i <= limits.length; i++) {
    const probability = i < limits.length ? limits[i].probability : 1;
    count += counts[i];
    total += counts[i];
    distance = max(distance, abs(total / n - probability));
    const expected = n * (probability - previous);
    // Too small for the test. It becomes a part of the next group.
    if (expected < 10 && i < limits.length) continue;
    if (expected < 1e-6) {
      assert.strictEqual(count, 0, `${label}: impossible values`);
    } else if (expected >= 5) {
      statistic += (count - expected) ** 2 / expected;
      groups++;
    }
    previous = probability;
    count = 0;
  }
  const p = groups < 2 ? 1 : gammaCdf((groups - 1) / 2, statistic / 2, true);
  assert.ok(p > 1e-4, `${label}: chi-squared test, p = ${p}`);
  // The probability of this is 5e-5.
  assert.ok(distance * sqrt(n) < 2.3,
            `${label}: distance ${distance * sqrt(n)}`);
}

// Name, arguments, distribution function. The parameters are on both sides of
// those where the implementation changes to another algorithm.
const continuous = [
  ['uniform', [], uniformCdf(0, 1)],
  ['uniform', [-3, 7], uniformCdf(-3, 7)],
  ['normal', [2, 3], (x) => normalCdf((x - 2) / 3)],
  ['logNormal', [0, 0.5], (x) => (x > 0 ? normalCdf(log(x) / 0.5) : 0)],
  // One of 70 values is too large for a double.
  ['logNormal', [705, 2], (x) => (x > 0 ? normalCdf((log(x) - 705) / 2) : 0)],
  ['exponential', [2], (x) => max(-expm1(-2 * x), 0)],
  ['pareto', [2, 0.5], (x) => (x < 2 ? 0 : 1 - (x / 2) ** -0.5)],
  ['pareto', [1, 6], (x) => (x < 1 ? 0 : 1 - x ** -6)],
  ['weibull', [1, 2], (x) => (x > 0 ? -expm1(-(x ** 2)) : 0)],
  ['weibull', [3, 0.1], (x) => (x > 0 ? -expm1(-((x / 3) ** 0.1)) : 0)],
  ['cauchy', [], (x) => (x < 0 ? Math.atan(-1 / x) / PI :
    1 - (x > 0 ? Math.atan(1 / x) / PI : 0.5))],
  ['cauchy', [-3, 2], (x) => 0.5 + Math.atan((x + 3) / 2) / PI],
  ['logistic', [1, 2], (x) => logisticCdf((x - 1) / 2)],
  ['laplace', [1, 2], (x) => laplaceCdf((x - 1) / 2)],
  ['gumbel', [1, 2], (x) => exp(-exp((1 - x) / 2))],
  ['rayleigh', [3], (x) => (x > 0 ? -expm1(-x * x / 18) : 0)],
  ...[[0, 4, 1], [0, 4, 0], [0, 4, 4], [0, 1e200, 3e199], [-8e307, 8e307, 0]]
    .map((args) => ['triangular', args, triangularCdf(...args)]),
  ['irwinHall', [0.5], uniformSumCdf([0.5])],
  ['irwinHall', [2.5], uniformSumCdf([1, 1, 0.5])],
  ['irwinHall', [3], uniformSumCdf([1, 1, 1])],
  ['bates', [4], uniformSumCdf([0.25, 0.25, 0.25, 0.25])],
  ...[0.01, 0.5, 0.999, 1, 1.5, 7, 1e4]
    .map((shape) => ['gamma', [shape, 2], (x) => gammaCdf(shape, x / 2)]),
  ...[0.1, 1, 2, 5]
    .map((freedom) => ['chiSquared', [freedom],
                       (x) => gammaCdf(freedom / 2, x / 2)]),
  ...[[2, 3], [0.3, 0.4], [0.05, 20], [1, 1], [1000, 2000]]
    .map(([a, b]) => ['beta', [a, b], (x) => {
      if (x <= 0) return 0;
      return x >= 1 ? 1 : betaCdf(a, b, log(x) - log1p(-x));
    }]),
  ...[0.01, 0.5, 1, 1.3, 1.999, 2, 5, 100]
    .map((freedom) => ['studentT', [freedom], studentCdf(freedom)]),
  ...[[0.01, 5], [5, 0.01], [0.02, 0.03], [0.5, 3], [1.5, 1.2], [1, 9],
      [2, 2], [6, 20]]
    .map((args) => ['fisherF', args, fisherCdf(...args)]),
  ...[[0, 0], [0.5, 1e-9], [0.5, 9e-6], [0.5, 1.1e-5], [-3, 0.5], [0.5, 2],
      [3, 50], [0.5, 9e5], [0.5, 1e7]]
    .map((args) => ['vonMises', args, vonMisesCdf(...args)]),
  ['vonMises', [1e6, 2], vonMisesCdf(1e6 % (2 * PI), 2)],
  ['empirical', [[6, 1, 2], { interpolate: true }],
   (x) => (x < 2 ? clamp(x - 1) / 2 : 0.5 + clamp((x - 2) / 4) / 2)],
];

const discrete = [
  ...[[1, 6], [-5, 12], [0, 3e9], [0, 2 ** 32], [0, 2 ** 40], [-(2 ** 51), 9]]
    .map((args) => ['int', args, integerCdf(...args)]),
  ['bernoulli', [0.3], discreteCdf([0.7, 0.3])],
  ...[0.2, 0.999, 1e-10, 3e-16]
    .map((p) => ['geometric', [p],
                 (k) => (k < 0 ? 0 : -expm1((k + 1) * log1p(-p)))]),
  ...[0.5, 9.99, 10, 100, 1e5, 2 ** 28 - 1, 2 ** 28, 2 ** 44, 2 ** 50]
    .map((mean) => ['poisson', [mean], poissonCdf(mean)]),
  ...[[2, 0.75], [20, 0.3], [20, 0.7], [1000, 0.0099], [1000, 0.01],
      [1000, 0.4], [1e5, 0.95], [2 ** 29 - 1, 0.5], [2 ** 29, 0.5],
      [2 ** 50, 0.3], [2 ** 50, 0.75], [2 ** 50, 5e-15], [2 ** 50, 2 ** -44],
      [2 ** 50, 1 - 2 ** -44]]
    .map((args) => ['binomial', args, binomialCdf(...args)]),
  ...[[5, 0.4], [30, 0.4], [0.5, 0.01], [0.01, 0.0004], [0.7, 1e-12],
      [5, 1e-40]]
    .map((args) => ['negativeBinomial', args, negativeBinomialCdf(...args)]),
  ...[[3, 1], [100, 0], [100, 1.1], [60_000, 0.5], [1e6, 0], [1e6 + 1, 1],
      [2 ** 32, 1.1], [2 ** 40, 0.3], [2 ** 50, 0.5], [2 ** 50, 0.9],
      [2 ** 40, 3]]
    .map((args) => ['zipf', args, zipfCdf(...args)]),
  ...[[50, 20, 10], [1000, 900, 300], [2 ** 31, 2 ** 30, 2 ** 30]]
    .map((args) => ['hypergeometric', args, hypergeometricCdf(...args)]),
  ['weighted', [[1, 0, 3, 2]], discreteCdf([1, 0, 3, 2])],
  ['empirical', [[0, 1, 2]], discreteCdf([1, 1, 1])],
  ['empirical', [[2, 0, 1], { weights: [4, 1, 2] }], discreteCdf([1, 2, 4])],
];

// These use a table if it is not too large, after the first values.
const direct = {
  poisson: binding.kPoisson,
  binomial: binding.kBinomial,
  negativeBinomial: binding.kNegativeBinomial,
  zipf: binding.kZipf,
};

for (const [list, isInteger] of [[continuous, false], [discrete, true]]) {
  for (const [name, args, cdf] of list) {
    test(`${name}(${JSON.stringify(args).slice(1, -1)})`, () => {
      const limits = getLimits(cdf, isInteger);
      const values = new Float64Array(500_000);
      const seed = `${name} ${args}`;
      const sampler = new SeededRandom(seed)[name](...args);
      check(sampler.fill(values), limits, 'sampler');
      if (isInteger) assert.ok(values.every(Number.isInteger));

      if (direct[name] !== undefined) {
        const state = new Uint8Array(binding.kStateSize);
        binding.init(state, direct[name], new SeededRandom(seed).seed, 3,
                     args[0], args[1] ?? 0, 0);
        binding.fill(state, undefined, values, 0, values.length);
        check(values, limits, 'without a table');
        if (isInteger) assert.ok(values.every(Number.isInteger));
      }

      // Some of the algorithms are different.
      const random = new SeededRandom(seed);
      const source = () => random.random();
      check(new SeededRandom({ source })[name](...args)
              .fill(new Float64Array(100_000)), limits, 'custom source');
    });
  }
}

test('truncate()', () => {
  const low = normalCdf(1);
  const range = normalCdf(2.5) - low;
  check(new SeededRandom(1).normal().truncate(1, 2.5)
          .fill(new Float64Array(500_000)),
        getLimits((x) => clamp((normalCdf(x) - low) / range), false),
        'normal');
});

test('the elements of vectors', () => {
  const random = new SeededRandom(1);
  for (const [sampler, isInteger, ...cdfs] of [
    [random.multinomial(50, [1, 6, 3]), true,
     binomialCdf(50, 0.1), binomialCdf(50, 0.6), binomialCdf(50, 0.3)],
    [random.dirichlet([0.5, 2, 1.5]), false,
     ...[0.5, 2, 1.5].map((a) => (x) => {
       if (x <= 0) return 0;
       return x >= 1 ? 1 : betaCdf(a, 4 - a, log(x) - log1p(-x));
     })],
    [random.multivariateNormal([1, 2], [[4, 1], [1, 2]]), false,
     (x) => normalCdf((x - 1) / 2), (x) => normalCdf((x - 2) / sqrt(2))],
  ]) {
    const { size } = sampler;
    const rows = sampler.fill(new Float64Array(200_000 * size));
    for (let i = 0; i < size; i++) {
      check(rows.filter((_, index) => index % size === i),
            getLimits(cdfs[i], isInteger), `element ${i}`);
    }
  }
});
