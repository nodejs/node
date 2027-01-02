// Flags: --experimental-random
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { test } = require('node:test');
const { SeededRandom } = require('node:util/random');

test('constant rate', () => {
  const times = [...new SeededRandom(1).arrivals(1000, { start: 50, end: 150 })];
  // The standard deviation is about 316.
  assert.ok(Math.abs(times.length - 100_000) < 1500, `${times.length}`);
  let last = 50;
  for (const time of times) {
    assert.ok(time > last && time < 150);
    last = time;
  }
});

test('the rate can change', () => {
  // The number of events in a range is the integral of the rate.
  const rate = (time) => (time < 10 ? 100 : time < 11 ? 5000 : 100 * (time - 11));
  const counts = [0, 0, 0];
  for (const time of new SeededRandom(1).arrivals(rate, { maxRate: 5000, end: 31 })) {
    counts[time < 10 ? 0 : time < 11 ? 1 : 2]++;
  }
  for (const [i, expected] of [1000, 5000, 20_000].entries()) {
    assert.ok(Math.abs(counts[i] - expected) < 5 * Math.sqrt(expected),
              `${counts[i]} instead of ${expected}`);
  }
});

test('the number of events in intervals has a Poisson distribution', () => {
  const n = 20_000;
  const counts = new Float64Array(n);
  const rate = (time) => (Math.floor(time) % 2 === 0 ? 20 : 5);
  for (const time of new SeededRandom(1).arrivals(rate, { maxRate: 25, end: n })) {
    counts[Math.floor(time)]++;
  }
  for (const [first, expected] of [[0, 20], [1, 5]]) {
    let sum = 0;
    let squares = 0;
    for (let i = first; i < n; i += 2) {
      sum += counts[i];
      squares += (counts[i] - expected) ** 2;
    }
    assert.ok(Math.abs(sum / (n / 2) / expected - 1) < 0.03);
    assert.ok(Math.abs(squares / (n / 2) / expected - 1) < 0.08);
  }
});

test('the rate can be a sampler', () => {
  const n = 20_000;
  for (const interval of [1, 4]) {
    const random = new SeededRandom(1);
    // A mean of 100 and a standard deviation of 50.
    const arrivals = random.arrivals(
      random.gamma(4, 25), { interval, start: 7, end: 7 + n });
    const counts = new Float64Array(n);
    let last = 7;
    for (const time of arrivals) {
      assert.ok(time >= last && time < 7 + n);
      last = time;
      counts[Math.floor(time - 7)]++;
    }
    let sum = 0;
    let squares = 0;
    let products = 0;
    for (let i = 0; i < n; i++) {
      sum += counts[i];
      squares += (counts[i] - 100) ** 2;
      if (i % 4 !== 0) products += (counts[i] - 100) * (counts[i - 1] - 100);
    }
    assert.ok(Math.abs(sum / n - 100) < 3, `${sum / n}`);
    // Poisson noise with a variance of 100, plus the variance of the rate.
    assert.ok(Math.abs(squares / n / 2600 - 1) < 0.12, `${squares / n}`);
    // Neighbors are only related if they have the same rate.
    const covariance = products / (n * 3 / 4);
    assert.ok(Math.abs(covariance - (interval === 1 ? 0 : 2500)) < 300,
              `${covariance}`);
  }
});

test('a sampler that always has the same rate', () => {
  // Intervals have no influence, events are not aligned to them.
  const random = new SeededRandom(1);
  const n = 100_000;
  const arrivals = random.arrivals(random.int(2, 2), { interval: 0.3, end: n });
  let count = 0;
  let last = 0;
  let squares = 0;
  for (const time of arrivals) {
    count++;
    squares += (time - last) ** 2;
    last = time;
  }
  assert.ok(Math.abs(count - 2 * n) < 2300, `${count}`);
  // Twice the square of the mean.
  assert.ok(Math.abs(squares / count - 0.5) < 0.015, `${squares / count}`);
});

test('is an iterator that can be repeated', () => {
  const create = () => new SeededRandom('a').arrivals(10);
  const times = create().take(100).toArray();
  assert.strictEqual(times.length, 100);
  assert.deepStrictEqual(create().take(100).toArray(), times);
  assert.deepStrictEqual(
    [...new SeededRandom(1).arrivals(10, { start: 5, end: 5 })], []);
});

test('all iterators behave in the same way', () => {
  const random = new SeededRandom(1);
  for (const create of [
    (end) => random.arrivals(100, { end }),
    (end) => random.arrivals(() => 50, { maxRate: 100, end }),
    (end) => random.arrivals(random.gamma(4, 25), { interval: 0.1, end }),
  ]) {
    const arrivals = create(1);
    assert.ok(arrivals instanceof Iterator);
    assert.strictEqual(arrivals[Symbol.iterator](), arrivals);
    const { value, done } = arrivals.next();
    assert.strictEqual(done, false);
    // Leaving a loop does not end the iterator.
    for (const time of arrivals) {
      assert.ok(time > value);
      break;
    }
    assert.ok(arrivals.toArray().length > 5);
    for (let i = 0; i < 3; i++) {
      assert.deepStrictEqual(arrivals.next(), { value: undefined, done: true });
    }
    assert.deepStrictEqual(create(0).next(), { value: undefined, done: true });
  }
});

test('the rate function is called when it is needed', () => {
  const rate = common.mustCall(() => 1);
  const arrivals = new SeededRandom(1).arrivals(rate, { maxRate: 1 });
  assert.ok(arrivals.next().value > 0);
});

test('without events', () => {
  assert.deepStrictEqual(
    [...new SeededRandom(1).arrivals(() => 0, { maxRate: 10, end: 1000 })], []);
  // More candidates than are allowed if there is no end.
  assert.deepStrictEqual(
    [...new SeededRandom(1).arrivals(() => 0, { maxRate: 1.1e7, end: 1 })], []);
  assert.throws(() => new SeededRandom(1).arrivals(() => 0, { maxRate: 10 }).next(),
                { code: 'ERR_OPERATION_FAILED' });

  const random = new SeededRandom(1);
  const zero = random.int(0, 0);
  assert.deepStrictEqual(
    [...random.arrivals(zero, { interval: 1, end: 1000 })], []);
  assert.throws(() => random.arrivals(zero, { interval: 1 }).next(),
                { code: 'ERR_OPERATION_FAILED' });
});

test('invalid arguments', () => {
  const random = new SeededRandom(1);
  for (const rate of [undefined, '1', {}, 1n]) {
    assert.throws(() => random.arrivals(rate), { code: 'ERR_INVALID_ARG_TYPE' });
  }
  for (const rate of [0, -1, NaN, Infinity]) {
    assert.throws(() => random.arrivals(rate), { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => random.arrivals(() => 1, { maxRate: rate }),
                  { code: 'ERR_OUT_OF_RANGE' });
  }
  assert.throws(() => random.arrivals(() => 1), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => random.arrivals(1, null), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => random.arrivals(1, { maxRate: 1 }),
                { code: 'ERR_INVALID_ARG_VALUE' });
  for (const options of [{ start: NaN }, { start: Infinity }, { end: NaN },
                         { end: -1 }, { start: 2, end: 1 }]) {
    assert.throws(() => random.arrivals(1, options),
                  { code: 'ERR_OUT_OF_RANGE' });
  }
  const sampler = random.int(-1, -1);
  assert.throws(() => random.arrivals(sampler),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => random.arrivals(sampler, { interval: 0 }),
                { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => random.arrivals(sampler, { interval: 1, maxRate: 1 }),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => random.arrivals(1, { interval: 1 }),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => random.arrivals(sampler, { interval: 1 }).next(),
                { code: 'ERR_OUT_OF_RANGE' });
  for (const value of [-1, 1.1, NaN]) {
    const arrivals = random.arrivals(() => value, { maxRate: 1 });
    assert.throws(() => arrivals.next(), { code: 'ERR_OUT_OF_RANGE' });
  }
  assert.throws(() => random.arrivals(() => '1', { maxRate: 1 }).next(),
                { code: 'ERR_INVALID_RETURN_VALUE' });
});

test('rates that are too high for the precision of the times', () => {
  const start = 2 ** 60;
  const end = start + 1024;
  const expected = { code: 'ERR_OPERATION_FAILED' };
  const random = new SeededRandom(1);
  assert.throws(() => random.arrivals(1, { start, end }).toArray(), expected);
  for (const rate of [0, 1]) {
    assert.throws(
      () => random.arrivals(() => rate, { maxRate: 1, start, end }).toArray(),
      expected);
  }
  // Finished iterators remain finished.
  for (const args of [[1, { start, end: start }],
                      [() => 1, { maxRate: 1, start, end: start }]]) {
    const arrivals = random.arrivals(...args);
    for (let i = 0; i < 1000; i++) {
      assert.deepStrictEqual(arrivals.next(), { value: undefined, done: true });
    }
  }
  // Some of the times are equal, but they advance.
  const times = random.arrivals(1 / 256, { start, end: start + 2 ** 18 }).toArray();
  assert.ok(times.length > 800 && times.length < 1250);
});

test('arrivals() with a start that is much larger than the gaps', () => {
  // Such as nanoseconds since 1970, which have a precision of 256.
  const start = 1.7e18;
  const n = 1_000_000;
  const end = start + 100 * n;
  for (const [rate, options] of [[0.01, {}], [() => 0.01, { maxRate: 0.01 }]]) {
    const { length } =
      new SeededRandom(1).arrivals(rate, { ...options, start, end }).toArray();
    assert.ok(Math.abs(length - n) < 5 * Math.sqrt(n), `${length}`);
  }
});
