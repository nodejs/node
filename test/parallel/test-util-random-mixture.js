// Flags: --experimental-random
'use strict';

require('../common');
const assert = require('node:assert');
const { test } = require('node:test');
const { Sampler, SeededRandom } = require('node:util/random');

function create(seed = 1) {
  const random = new SeededRandom(seed);
  return random.mixture(
    [random.uniform(0, 1), random.uniform(10, 11), random.uniform(20, 21)],
    [70, 0, 30]);
}

test('takes values from the samplers', () => {
  const n = 1_000_000;
  const values = create().fill(new Float64Array(n));
  const counts = [0, 0, 0];
  for (const value of values) {
    const index = Math.floor(value / 10);
    assert.ok(value - 10 * index < 1);
    counts[index]++;
  }
  assert.strictEqual(counts[1], 0);
  assert.ok(Math.abs(counts[0] / n - 0.7) < 0.003, `${counts}`);

  // Whether a sampler is used does not depend on the previous value.
  let same = 0;
  for (let i = 1; i < n; i++) same += (values[i] < 10) === (values[i - 1] < 10);
  assert.ok(Math.abs(same / n - 0.58) < 0.003, `${same}`);
});

test('the weights are optional', () => {
  const random = new SeededRandom(1);
  const mixture = random.mixture([random.int(0, 0), random.int(1, 1)]);
  assert.ok(mixture instanceof Sampler);
  let sum = 0;
  for (let i = 0; i < 100_000; i++) sum += mixture.sample();
  assert.ok(Math.abs(sum - 50_000) < 1000, `${sum}`);
});

test('sample() and fill() continue the same sequence', () => {
  const expected = create().fill(new Float64Array(5000));
  const mixture = create();
  const actual = [];
  for (const length of [1, 15, 16, 17, 64, 300, 1000, 3000]) {
    actual.push(mixture.sample(), ...mixture.fill(new Float64Array(length)));
  }
  assert.deepStrictEqual(actual, [...expected.subarray(0, actual.length)]);
});

test('can be combined with everything else', () => {
  const random = new SeededRandom(1);
  const inner = random.mixture([random.normal(), random.normal(100)]);
  const outer = random.mixture([inner, random.poisson(4)], [1, 2])
    .truncate(0, 50);
  for (const value of outer.fill(new Float32Array(1000))) {
    assert.ok(value >= 0 && value <= 50);
  }

  const single = random.fork('a').normal();
  const mixture = random.mixture([random.fork('a').normal()], [3]);
  assert.deepStrictEqual(mixture.fill(new Float64Array(500)),
                         single.fill(new Float64Array(500)));
});

test('state', () => {
  const mixture = create();
  for (let i = 0; i < 300; i++) mixture.sample();
  const state = mixture.getState();
  const expected = mixture.fill(new Float64Array(1000));
  assert.deepStrictEqual(
    create(2).setState(state).fill(new Float64Array(1000)), expected);
  const random = new SeededRandom(1);
  assert.throws(() => random.mixture([random.normal()]).setState(state),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => random.normal().setState(state),
                { code: 'ERR_INVALID_ARG_VALUE' });
});

test('later changes to the arguments have no effect', () => {
  const random = new SeededRandom(1);
  const samplers = [random.int(1, 1)];
  const weights = [1];
  const mixture = random.mixture(samplers, weights);
  samplers[0] = undefined;
  weights[0] = NaN;
  assert.strictEqual(mixture.sample(), 1);
});

test('invalid arguments', () => {
  const random = new SeededRandom(1);
  const normal = random.normal();
  for (const samplers of [undefined, normal, {}, [1], [normal, null],
                          [random.dirichlet([1, 2])], [Sampler.prototype]]) {
    assert.throws(() => random.mixture(samplers),
                  { code: 'ERR_INVALID_ARG_TYPE' });
  }
  assert.throws(() => random.mixture([]), { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => random.mixture([normal], 1),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => random.mixture([normal], [1, 2]),
                { code: 'ERR_INVALID_ARG_VALUE' });
  for (const weights of [[-1], [0], [NaN], [Infinity]]) {
    assert.throws(() => random.mixture([normal], weights),
                  { code: 'ERR_OUT_OF_RANGE' });
  }
});
