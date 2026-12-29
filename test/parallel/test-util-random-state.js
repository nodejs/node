// Flags: --experimental-random
'use strict';

require('../common');
const assert = require('node:assert');
const { test } = require('node:test');
const { SeededRandom } = require('node:util/random');

const take = (sampler, count) => Array.from({ length: count },
                                            () => sampler.sample());

const samplers = {
  uniform: (r) => r.uniform(),
  gamma: (r) => r.gamma(0.5),
  poisson: (r) => r.poisson(100),
  zipf: (r) => r.zipf(1e6),
  hypergeometric: (r) => r.hypergeometric(50, 10, 20),
  weighted: (r) => r.weighted([1, 2, 3]),
  empirical: (r) => r.empirical([1, 2, 3]),
  truncated: (r) => r.normal(1, 2).truncate(0, 1),
  nested: (r) => r.poisson(5).truncate(1, 8).truncate(2, 9),
  multinomial: (r) => r.multinomial(100, [1, 2, 3]),
  dirichlet: (r) => r.dirichlet([1, 2]),
  multivariateNormal: (r) => r.multivariateNormal([0, 1], [[2, 1], [1, 2]]),
};

for (const [name, create] of Object.entries(samplers)) {
  test(`state of ${name}`, () => {
    // Before and after the switch to an alias table, and everywhere in the
    // buffer.
    for (const count of [0, 1, 16, 17, 300, 1000, 5000]) {
      const original = create(new SeededRandom(1));
      take(original, count);
      const state = original.getState();
      assert.ok(state instanceof Uint8Array);
      const expected = take(original, 1500);

      // Of a sampler that is new, and of one that is further ahead.
      const fresh = create(new SeededRandom(2));
      assert.strictEqual(fresh.setState(state), fresh);
      assert.deepStrictEqual(take(fresh, 1500), expected);
      fresh.setState(state);
      assert.deepStrictEqual(take(fresh, 1500), expected);

      // The state may be unaligned.
      const unaligned = new Uint8Array(state.length + 1);
      unaligned.set(state, 1);
      fresh.setState(unaligned.subarray(1));
      assert.deepStrictEqual(fresh.getState(), state);
    }
  });
}

test('state of SeededRandom', () => {
  const random = new SeededRandom('state');
  random.random();
  random.normal();
  for (const useExponential of [false, true]) {
    if (useExponential) random.choose([1, 2, 3], 1, { weights: [1, 2, 3] });
    const state = random.getState();
    const next = (r) => [
      r.seed,
      r.random(),
      r.pick([1, 2, 3, 4]),
      r.choose([1, 2, 3, 4], 2, { weights: [1, 2, 3, 4] }),
      r.normal().sample(),
      r.fork('a').random(),
    ];
    const expected = next(random);
    const other = new SeededRandom(1);
    other.choose([1, 2], 1, { weights: [1, 2] });
    assert.strictEqual(other.setState(state), other);
    assert.deepStrictEqual(next(other), expected);
    random.setState(state);
    assert.deepStrictEqual(next(random), expected);
  }
});

test('more than 2 ** 32 samplers', () => {
  // The number of streams follows the version, the type, and the seed.
  const random = new SeededRandom(1);
  const state = random.getState();
  new DataView(state.buffer).setFloat64(
    24, 2 ** 32 - 1, new Uint8Array(new Uint16Array([1]).buffer)[0] === 1);
  random.setState(state);
  const values = new Set();
  for (let i = 0; i < 4; i++) values.add(random.normal().sample());
  assert.strictEqual(values.size, 4);
});

test('invalid states', () => {
  const invalid = { code: 'ERR_INVALID_ARG_VALUE' };
  const random = new SeededRandom(1);
  for (const target of [random, random.normal(), random.dirichlet([1, 2])]) {
    for (const state of ['', [], null, new Float64Array(10)]) {
      assert.throws(() => target.setState(state),
                    { code: 'ERR_INVALID_ARG_TYPE' });
    }
    const state = target.getState();
    // Truncated at every length, and extended.
    for (let i = 0; i < state.length; i++) {
      assert.throws(() => target.setState(state.subarray(0, i)), invalid);
    }
    const longer = new Uint8Array(state.length + 8);
    longer.set(state);
    assert.throws(() => target.setState(longer), invalid);
    // Failed attempts have no effect.
    assert.deepStrictEqual(target.getState(), state);
  }

  // Of something else.
  const { getState, setState } = Object.getPrototypeOf(random.normal());
  assert.strictEqual(typeof getState, 'function');
  assert.strictEqual(typeof setState, 'function');
  const state = random.normal(0, 1).getState();
  for (const target of [
    random, random.normal(0, 2), random.logNormal(0, 1),
    random.normal(0, 1).truncate(0, 1), random.multivariateNormal([0], [[1]]),
  ]) {
    assert.throws(() => target.setState(state), invalid);
  }

  // Garbage never crashes.
  const poisson = random.poisson(100);
  const valid = poisson.getState();
  for (let i = 0; i < valid.length; i++) {
    for (const value of [0, 0x7f, 0xff]) {
      const corrupt = valid.slice();
      corrupt[i] = value;
      try {
        poisson.setState(corrupt);
      } catch (error) {
        assert.strictEqual(error.code, 'ERR_INVALID_ARG_VALUE');
      }
      assert.strictEqual(typeof poisson.sample(), 'number');
    }
  }
});

test('custom sources have no state', () => {
  const random = new SeededRandom({ source: Math.random });
  const state = new SeededRandom(1).getState();
  const expected = { code: 'ERR_INVALID_STATE' };
  assert.throws(() => random.getState(), expected);
  assert.throws(() => random.setState(state), expected);
  assert.throws(() => random.normal().getState(), expected);
  assert.throws(() => random.fork('a'), expected);
});

test('fork()', () => {
  const values = (r) => [r.random(), ...take(r.normal(), 3)];
  const a = new SeededRandom(1);
  const expected = values(a.fork('worker'));
  // Nothing that happens to the parent has an influence.
  a.random();
  a.normal();
  a.fork('other');
  assert.deepStrictEqual(values(a.fork('worker')), expected);
  assert.deepStrictEqual(values(new SeededRandom(1).fork('worker')), expected);
  // The seed of the child is sufficient to replay it.
  assert.deepStrictEqual(values(new SeededRandom(a.fork('worker').seed)), expected);

  assert.strictEqual(a.fork(7).seed, a.fork('7').seed);
  const seeds = new Set([a.seed, new SeededRandom('worker').seed]);
  for (let i = 0; i < 1000; i++) seeds.add(a.fork(i).seed);
  seeds.add(a.fork('').seed);
  seeds.add(a.fork('').fork('').seed);
  seeds.add(new SeededRandom(2).fork('worker').seed);
  seeds.add(a.fork('worker').seed);
  assert.strictEqual(seeds.size, 1006);

  for (const name of [undefined, null, {}, 1n]) {
    assert.throws(() => a.fork(name), { code: 'ERR_INVALID_ARG_TYPE' });
  }
  assert.throws(() => a.fork(1.5), { code: 'ERR_OUT_OF_RANGE' });
});
