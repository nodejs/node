// Flags: --experimental-collections
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { inspect } = require('node:util');

common.expectWarning(
  'ExperimentalWarning',
  'node:collections/sketch is an experimental feature and might change at ' +
  'any time');

const {
  CountMinSketch,
  HyperLogLog,
  ProgressiveSketch,
} = require('node:collections/sketch');

assert.throws(() => require('collections/sketch'),
              { code: 'MODULE_NOT_FOUND' });

// A deterministic pseudo-random number generator (mulberry32).
function random(seed) {
  return () => {
    seed = (seed + 0x6d2b79f5) | 0;
    let t = Math.imul(seed ^ (seed >>> 15), 1 | seed);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}

const invalidKeys = [undefined, null, true, {}, Symbol('s')];

{
  // HyperLogLog construction and validation.
  const sketch = new HyperLogLog();
  assert.strictEqual(sketch.precision, 14);
  assert.strictEqual(sketch.seed, 0);
  assert.strictEqual(sketch.count(), 0);
  assert.strictEqual(new HyperLogLog({ precision: 4, seed: 9 }).seed, 9);
  for (const precision of [3, 19, 10.5]) {
    assert.throws(() => new HyperLogLog({ precision }),
                  { code: 'ERR_OUT_OF_RANGE' });
  }
  assert.throws(() => new HyperLogLog({ precision: '10' }),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new HyperLogLog(null), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new HyperLogLog({ seed: -1 }),
                { code: 'ERR_OUT_OF_RANGE' });
  for (const key of invalidKeys) {
    assert.throws(() => sketch.add(key), { code: 'ERR_INVALID_ARG_TYPE' });
  }
}

{
  // Small cardinalities are exact or nearly so.
  const sketch = new HyperLogLog();
  assert.strictEqual(sketch.add('a'), sketch);
  assert.strictEqual(sketch.count(), 1);
  sketch.add('a');
  assert.strictEqual(sketch.count(), 1);
  // Equal keys under SameValueZero count once.
  sketch.add(0).add(-0).add(NaN).add(Number('NaN'));
  assert.strictEqual(sketch.count(), 3);
  // Keys of different types are different keys.
  sketch.add(1n).add(new Uint8Array([1])).add('1').add(1);
  assert.strictEqual(sketch.count(), 7);
  for (let i = 0; i < 100; i++) sketch.add(`k${i}`);
  assert.strictEqual(sketch.count(), 107);
}

{
  // The relative error stays within a few standard errors
  // (1.04 / sqrt(2 ** precision)) across the whole range, including the
  // range where plain HyperLogLog needs linear counting or bias correction.
  for (const precision of [8, 12, 14]) {
    const standardError = 1.04 / Math.sqrt(2 ** precision);
    const sketch = new HyperLogLog({ precision });
    let added = 0;
    for (const target of [10, 100, 1000, 5000, 20000, 60000, 200000]) {
      while (added < target) sketch.add(`item:${added++}`);
      const error = Math.abs(sketch.count() - target) / target;
      assert.ok(error < Math.max(4 * standardError, 0.02),
                `precision ${precision}, ${target}: ${sketch.count()}`);
    }
  }

  // The mean over many seeds is unbiased.
  const precision = 10;
  for (const target of [500, 3000, 20000]) {
    let sum = 0;
    for (let seed = 0; seed < 30; seed++) {
      const sketch = new HyperLogLog({ precision, seed });
      for (let i = 0; i < target; i++) sketch.add(i);
      sum += sketch.count() / target;
    }
    const bias = sum / 30 - 1;
    assert.ok(Math.abs(bias) < 0.02, `bias ${bias} at ${target}`);
  }
}

{
  // HyperLogLog merge(), clear() and serialization.
  const a = new HyperLogLog({ precision: 12 });
  const b = new HyperLogLog({ precision: 12 });
  const all = new HyperLogLog({ precision: 12 });
  for (let i = 0; i < 30000; i++) {
    (i % 3 === 0 ? a : b).add(i);
    all.add(i);
  }
  // Overlapping keys.
  for (let i = 0; i < 5000; i++) a.add(i);
  assert.strictEqual(a.merge(b), a);
  assert.deepStrictEqual(a.toUint8Array(), all.toUint8Array());
  assert.strictEqual(a.count(), all.count());
  assert.throws(() => a.merge(new HyperLogLog({ precision: 13 })),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => a.merge(new HyperLogLog({ precision: 12, seed: 1 })),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => a.merge({}), { code: 'ERR_INVALID_ARG_TYPE' });

  const bytes = all.toUint8Array();
  assert.strictEqual(bytes.length, 8 + 4096);
  const copy = HyperLogLog.fromUint8Array(bytes);
  assert.strictEqual(copy.precision, 12);
  assert.strictEqual(copy.count(), all.count());
  const seeded = HyperLogLog.fromUint8Array(
    new HyperLogLog({ precision: 4, seed: 123 }).add('x').toUint8Array());
  assert.strictEqual(seeded.seed, 123);
  assert.strictEqual(seeded.count(), 1);
  assert.throws(() => HyperLogLog.fromUint8Array(bytes.subarray(1)),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => HyperLogLog.fromUint8Array(bytes.subarray(0, 100)),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => HyperLogLog.fromUint8Array(null),
                { code: 'ERR_INVALID_ARG_TYPE' });
  const corrupt = new Uint8Array(bytes);
  corrupt[10] = 60; // Larger than any rank for precision 12.
  assert.throws(() => HyperLogLog.fromUint8Array(corrupt),
                { code: 'ERR_INVALID_ARG_VALUE' });

  all.clear();
  assert.strictEqual(all.count(), 0);
  assert.ok(copy.count() > 0);
}

{
  // HyperLogLog inspection.
  const sketch = new HyperLogLog({ precision: 10 });
  assert.strictEqual(inspect(sketch), 'HyperLogLog { precision: 10 }');
  assert.strictEqual(inspect({ a: { b: sketch } }, { depth: 1 }),
                     '{ a: { b: [HyperLogLog] } }');
  assert.strictEqual(Object.prototype.toString.call(sketch),
                     '[object HyperLogLog]');
  assert.strictEqual(sketch[Symbol.iterator], undefined);
}

{
  // CountMinSketch construction and validation.
  const sized = new CountMinSketch({ epsilon: 0.01, delta: 0.01 });
  assert.strictEqual(sized.width, 272);
  assert.strictEqual(sized.depth, 5);
  assert.strictEqual(sized.update, 'standard');
  assert.strictEqual(sized.total, 0);
  const defaults = new CountMinSketch({ epsilon: 0.001 });
  assert.strictEqual(defaults.width, 2719);
  assert.strictEqual(defaults.depth, 5);
  const explicit = new CountMinSketch({ width: 100 });
  assert.strictEqual(explicit.width, 100);
  assert.strictEqual(explicit.depth, 4);
  const conservative = new CountMinSketch({ width: 10, depth: 2,
                                            update: 'conservative',
                                            seed: 3 });
  assert.strictEqual(conservative.update, 'conservative');
  assert.strictEqual(conservative.seed, 3);

  assert.throws(() => new CountMinSketch(), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new CountMinSketch({}),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => new CountMinSketch({ width: 10, epsilon: 0.1 }),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => new CountMinSketch({ depth: 2, delta: 0.1 }),
                { code: 'ERR_INVALID_ARG_VALUE' });
  for (const epsilon of [0, 1, -1, NaN]) {
    assert.throws(() => new CountMinSketch({ epsilon }),
                  { code: 'ERR_OUT_OF_RANGE' });
  }
  assert.throws(() => new CountMinSketch({ delta: 1 }),
                { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => new CountMinSketch({ epsilon: '0.1' }),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new CountMinSketch({ width: 0 }),
                { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => new CountMinSketch({ width: 10, depth: 33 }),
                { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => new CountMinSketch({ width: 2 ** 27, depth: 4 }),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => new CountMinSketch({ width: 10, update: 'fast' }),
                { code: 'ERR_INVALID_ARG_VALUE' });

  for (const count of [-1, NaN, Infinity]) {
    assert.throws(() => explicit.add('a', count),
                  { code: 'ERR_OUT_OF_RANGE' });
  }
  assert.throws(() => explicit.add('a', '1'),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => explicit.add('a', 1n),
                { code: 'ERR_INVALID_ARG_TYPE' });
  for (const key of invalidKeys) {
    assert.throws(() => explicit.add(key), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => explicit.estimate(key),
                  { code: 'ERR_INVALID_ARG_TYPE' });
  }
  assert.strictEqual(explicit.total, 0);
}

{
  // Basic counting.
  for (const update of ['standard', 'conservative']) {
    const sketch = new CountMinSketch({ width: 1000, depth: 4, update });
    assert.strictEqual(sketch.estimate('a'), 0);
    assert.strictEqual(sketch.add('a'), 1);
    assert.strictEqual(sketch.add('a', 2), 3);
    assert.strictEqual(sketch.add('b', 0.5), 0.5);
    assert.strictEqual(sketch.add(-0, 4), 4);
    assert.strictEqual(sketch.add(0), 5);
    assert.strictEqual(sketch.add(NaN), 1);
    assert.strictEqual(sketch.estimate('a'), 3);
    assert.strictEqual(sketch.estimate('b'), 0.5);
    assert.strictEqual(sketch.estimate(0), 5);
    assert.strictEqual(sketch.estimate(Number('NaN')), 1);
    assert.strictEqual(sketch.total, 9.5);
    sketch.clear();
    assert.strictEqual(sketch.total, 0);
    assert.strictEqual(sketch.estimate('a'), 0);
  }
}

{
  // Estimates on a skewed stream are never below the true count, and stay
  // within epsilon * total for nearly all keys (the guarantee is per key,
  // with probability 1 - delta). Conservative update is at least as
  // accurate.
  const epsilon = 0.002;
  const delta = 0.01;
  const standard = new CountMinSketch({ epsilon, delta });
  const conservative = new CountMinSketch({ epsilon, delta,
                                            update: 'conservative' });
  const truth = new Map();
  const rand = random(1);
  const total = 100000;
  for (let i = 0; i < total; i++) {
    // Zipf-like: small keys are frequent, and there is a long tail.
    const head = Math.floor(1 / (rand() + 1e-4));
    const key = `k${head + Math.floor(rand() * 50) * 10000}`;
    truth.set(key, (truth.get(key) ?? 0) + 1);
    standard.add(key);
    conservative.add(key);
  }
  assert.strictEqual(standard.total, total);
  let standardFailures = 0;
  let conservativeError = 0;
  let standardError = 0;
  for (const [key, count] of truth) {
    const s = standard.estimate(key);
    const c = conservative.estimate(key);
    assert.ok(s >= count);
    assert.ok(c >= count);
    assert.ok(c <= s);
    if (s - count > epsilon * total) standardFailures++;
    standardError += s - count;
    conservativeError += c - count;
  }
  assert.ok(standardFailures <= truth.size * delta,
            `${standardFailures} of ${truth.size}`);
  assert.ok(conservativeError <= standardError);
}

{
  // CountMinSketch merge() and serialization.
  const a = new CountMinSketch({ width: 500, depth: 3, seed: 8 });
  const b = new CountMinSketch({ width: 500, depth: 3, seed: 8 });
  const all = new CountMinSketch({ width: 500, depth: 3, seed: 8 });
  for (let i = 0; i < 5000; i++) {
    const key = i % 700;
    (i & 1 ? a : b).add(key, 2);
    all.add(key, 2);
  }
  assert.strictEqual(a.merge(b), a);
  assert.strictEqual(a.total, 10000);
  assert.deepStrictEqual(a.toUint8Array(), all.toUint8Array());
  assert.throws(() => a.merge(new CountMinSketch({ width: 500, depth: 4,
                                                   seed: 8 })),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => a.merge(new CountMinSketch({ width: 500, depth: 3 })),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => a.merge(new HyperLogLog()),
                { code: 'ERR_INVALID_ARG_TYPE' });

  const conservative = new CountMinSketch({ width: 50, depth: 2,
                                            update: 'conservative' });
  conservative.add('x', 3);
  for (const sketch of [all, conservative]) {
    const bytes = sketch.toUint8Array();
    assert.strictEqual(bytes.length, 24 + sketch.width * sketch.depth * 8);
    const copy = CountMinSketch.fromUint8Array(bytes);
    assert.strictEqual(copy.width, sketch.width);
    assert.strictEqual(copy.depth, sketch.depth);
    assert.strictEqual(copy.seed, sketch.seed);
    assert.strictEqual(copy.update, sketch.update);
    assert.strictEqual(copy.total, sketch.total);
    assert.deepStrictEqual(copy.toUint8Array(), bytes);
    const padded = Buffer.alloc(bytes.length + 1);
    padded.set(bytes, 1);
    assert.deepStrictEqual(
      CountMinSketch.fromUint8Array(padded.subarray(1)).toUint8Array(), bytes);
  }
  assert.strictEqual(
    CountMinSketch.fromUint8Array(all.toUint8Array()).estimate(5),
    all.estimate(5));
  const bytes = all.toUint8Array();
  assert.throws(() => CountMinSketch.fromUint8Array(bytes.subarray(8)),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => CountMinSketch.fromUint8Array(bytes.subarray(0, 100)),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => HyperLogLog.fromUint8Array(bytes),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(
    () => CountMinSketch.fromUint8Array(new HyperLogLog().toUint8Array()),
    { code: 'ERR_INVALID_ARG_VALUE' });
}

{
  // CountMinSketch inspection.
  const sketch = new CountMinSketch({ width: 10, depth: 2 });
  sketch.add('a', 3);
  assert.strictEqual(inspect(sketch),
                     'CountMinSketch { width: 10, depth: 2, total: 3 }');
  assert.strictEqual(inspect({ a: { b: sketch } }, { depth: 1 }),
                     '{ a: { b: [CountMinSketch] } }');
  assert.strictEqual(Object.prototype.toString.call(sketch),
                     '[object CountMinSketch]');
  assert.strictEqual(sketch[Symbol.iterator], undefined);
}

{
  // CountMinSketch.fromUint8Array() rejects counts that cannot occur.
  const bytes = new CountMinSketch({ width: 2, depth: 1 }).toUint8Array();
  const view = new DataView(bytes.buffer);
  for (const offset of [16, 24, 32]) {  // The total and the two counters
    for (const value of [NaN, -1]) {
      view.setFloat64(offset, value, true);
      assert.throws(() => CountMinSketch.fromUint8Array(bytes),
                    { code: 'ERR_INVALID_ARG_VALUE' });
    }
    view.setFloat64(offset, 0, true);
  }
  assert.strictEqual(CountMinSketch.fromUint8Array(bytes).total, 0);
}

{
  // HyperLogLog reduce() gives the sketch that a lower precision would have.
  for (const precision of [4, 5, 8, 12, 14, 18]) {
    for (const keys of [0, 1, 50, 30000]) {
      const sketch = new HyperLogLog({ precision, seed: 5 });
      const direct = [];
      for (let p = 4; p <= precision; p++) {
        direct.push(new HyperLogLog({ precision: p, seed: 5 }));
      }
      for (let i = 0; i < keys; i++) {
        sketch.add(i);
        for (const other of direct) other.add(i);
      }
      const before = sketch.toUint8Array();
      for (const other of direct) {
        const reduced = sketch.reduce(other.precision);
        assert.notStrictEqual(reduced, sketch);
        assert.strictEqual(reduced.precision, other.precision);
        assert.strictEqual(reduced.seed, 5);
        assert.deepStrictEqual(reduced.toUint8Array(), other.toUint8Array());
        // The sketches don't share registers.
        reduced.clear();
        assert.deepStrictEqual(sketch.toUint8Array(), before);
      }
    }
  }

  // Including for the largest ranks, which keys practically never reach.
  const bytes = new HyperLogLog({ precision: 6 }).toUint8Array();
  bytes[8 + 4] = 65 - 6;
  bytes[8 + 8 + 1] = 65 - 6;
  const reduced = HyperLogLog.fromUint8Array(bytes).reduce(4).toUint8Array();
  assert.strictEqual(reduced[8 + 1], 65 - 4);
  assert.strictEqual(reduced[8 + 2], 2);
  HyperLogLog.fromUint8Array(reduced);

  // Sketches of different precision can be merged by reducing one.
  const a = new HyperLogLog({ precision: 10 });
  const b = new HyperLogLog({ precision: 14 });
  const all = new HyperLogLog({ precision: 10 });
  for (let i = 0; i < 5000; i++) {
    a.add(i);
    b.add(i + 3000);
    all.add(i).add(i + 3000);
  }
  a.merge(b.reduce(a.precision));
  assert.deepStrictEqual(a.toUint8Array(), all.toUint8Array());

  for (const precision of [3, 11, 4.5]) {
    assert.throws(() => a.reduce(precision), { code: 'ERR_OUT_OF_RANGE' });
  }
  for (const precision of [undefined, '8']) {
    assert.throws(() => a.reduce(precision), { code: 'ERR_INVALID_ARG_TYPE' });
  }
}

function progressive(options, keys, start = 0) {
  const sketch = new ProgressiveSketch(options);
  for (let i = start; i < start + keys; i++) sketch.add(i);
  return sketch;
}

{
  // ProgressiveSketch construction and validation.
  const sketch = new ProgressiveSketch();
  assert.strictEqual(sketch.capacity, 1024);
  assert.strictEqual(sketch.seed, 0);
  assert.strictEqual(sketch.size, 0);
  assert.strictEqual(sketch.exact, true);
  assert.strictEqual(sketch.count(), 0);
  assert.strictEqual(new ProgressiveSketch({ seed: 9 }).seed, 9);
  for (const capacity of [0, 1, 2.5, 2 ** 24 + 1]) {
    assert.throws(() => new ProgressiveSketch({ capacity }),
                  { code: 'ERR_OUT_OF_RANGE' });
  }
  assert.throws(() => new ProgressiveSketch({ capacity: '10' }),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new ProgressiveSketch(null),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new ProgressiveSketch({ seed: -1 }),
                { code: 'ERR_OUT_OF_RANGE' });
  for (const key of invalidKeys) {
    assert.throws(() => sketch.add(key), { code: 'ERR_INVALID_ARG_TYPE' });
  }
  assert.strictEqual(sketch.count(), 0);
}

{
  // The count is exact until a key is left out.
  const sketch = new ProgressiveSketch({ capacity: 100 });
  assert.strictEqual(sketch.add('a'), sketch);
  sketch.add('a').add(0).add(-0).add(NaN).add(Number('NaN')).add(1n).add('1');
  assert.strictEqual(sketch.count(), 5);
  for (let round = 0; round < 5; round++) {
    for (let i = 0; i < 95; i++) sketch.add(`k${i}`);
    assert.strictEqual(sketch.count(), 100);
    assert.strictEqual(sketch.size, 100);
    assert.strictEqual(sketch.exact, true);
  }
  sketch.add('one more');
  assert.strictEqual(sketch.exact, false);
  assert.strictEqual(sketch.size, 100);
  sketch.clear();
  assert.strictEqual(sketch.exact, true);
  assert.strictEqual(sketch.count(), 0);
  assert.strictEqual(sketch.add('a').count(), 1);
  assert.strictEqual(sketch.capacity, 100);
}

{
  // The sketch has the smallest distinct hashes, for any order of the keys,
  // any repetition, and whenever it is read.
  const keys = 3000;
  const everything = progressive({ capacity: keys }, keys);
  assert.strictEqual(everything.exact, true);
  const hashes = everything.toUint8Array().subarray(16);
  assert.strictEqual(hashes.length, keys * 8);
  const view = new DataView(hashes.buffer, hashes.byteOffset);
  for (let i = 1; i < keys; i++) {
    assert.ok(view.getBigUint64(i * 8 - 8, true) <
              view.getBigUint64(i * 8, true));
  }
  const rand = random(3);
  for (const capacity of [2, 3, 7, 8, 15, 16, 17, 100, 1024, 2999, 3000]) {
    const sketch = new ProgressiveSketch({ capacity });
    for (let i = 0; i < keys; i++) {
      sketch.add(keys - 1 - i);
      if (rand() < 0.5) sketch.add(keys - 1 - Math.floor(rand() * (i + 1)));
      if (rand() < 0.01) {
        const distinct = i + 1;
        assert.strictEqual(sketch.size, Math.min(distinct, capacity));
        assert.strictEqual(sketch.exact, distinct <= capacity);
      }
    }
    assert.strictEqual(sketch.exact, capacity === keys);
    assert.deepStrictEqual(sketch.toUint8Array().subarray(16),
                           hashes.subarray(0, capacity * 8));
  }
}

{
  // Every prefix is the sketch with a smaller capacity.
  for (const keys of [40, 41, 5000]) {
    const bytes = progressive({ capacity: 40, seed: 7 }, keys).toUint8Array();
    assert.strictEqual(bytes.length, 16 + 40 * 8);
    for (let length = 16 + 2 * 8; length <= bytes.length; length++) {
      const size = Math.floor((length - 16) / 8);
      const sketch = ProgressiveSketch.fromUint8Array(bytes.subarray(0, length));
      const direct = progressive({ capacity: size, seed: 7 }, keys);
      assert.strictEqual(sketch.capacity, size);
      assert.strictEqual(sketch.size, size);
      assert.strictEqual(sketch.seed, 7);
      assert.strictEqual(sketch.exact, direct.exact);
      assert.strictEqual(sketch.exact, keys === 40 && size === 40);
      assert.strictEqual(sketch.count(), direct.count());
      assert.deepStrictEqual(sketch.toUint8Array(), direct.toUint8Array());
      // Keys can still be added to it.
      if (length % 8 === 0) {
        for (let i = 0; i < 200; i++) {
          sketch.add(`more ${i}`);
          direct.add(`more ${i}`);
        }
        assert.deepStrictEqual(sketch.toUint8Array(), direct.toUint8Array());
      }
    }
    for (let length = 0; length < 16 + 2 * 8; length++) {
      assert.throws(
        () => ProgressiveSketch.fromUint8Array(bytes.subarray(0, length)),
        { code: 'ERR_INVALID_ARG_VALUE' });
    }
  }
}

{
  // The error is close to 1 / sqrt(capacity - 2), without a bias, for a sketch
  // that has been cut too.
  const keys = 5000;
  const trials = 100;
  const errors = { 64: [], 256: [], 1024: [] };
  for (let seed = 0; seed < trials; seed++) {
    const bytes = progressive({ seed }, keys).toUint8Array();
    for (const size of [64, 256, 1024]) {
      const sketch =
        ProgressiveSketch.fromUint8Array(bytes.subarray(0, 16 + size * 8));
      errors[size].push(sketch.count() / keys - 1);
    }
  }
  for (const size of [64, 256, 1024]) {
    const expected = 1 / Math.sqrt(size - 2);
    const mean = errors[size].reduce((a, b) => a + b) / trials;
    const rms =
      Math.sqrt(errors[size].reduce((a, b) => a + b * b, 0) / trials);
    assert.ok(Math.abs(mean) < 0.4 * expected, `${size}: mean ${mean}`);
    assert.ok(rms > 0.6 * expected && rms < 1.4 * expected,
              `${size}: rms ${rms}`);
  }
}

{
  // ProgressiveSketch merge(). The result is the sketch of all the keys, with
  // the smallest capacity of the first sketch and those that are not exact.
  for (const [capacityA, keysA, capacityB, keysB, expected] of [
    [100, 50, 100, 20, 100],
    [100, 50, 20, 20, 100],
    [100, 80, 200, 150, 100],
    [100, 5000, 100, 5000, 100],
    [100, 5000, 30, 5000, 30],
    [100, 10, 30, 5000, 30],
    [30, 5000, 100, 5000, 30],
    [30, 10, 100, 5000, 30],
    [1000, 0, 16, 17, 16],
    [16, 16, 16, 16, 16],
    [16, 0, 16, 0, 16],
  ]) {
    const start = Math.floor(keysA / 2);
    const a = progressive({ capacity: capacityA }, keysA);
    const b = progressive({ capacity: capacityB }, keysB, start);
    const before = b.toUint8Array();
    const all = progressive({ capacity: expected }, keysA);
    for (let i = start; i < start + keysB; i++) all.add(i);
    assert.strictEqual(a.merge(b), a);
    assert.strictEqual(a.capacity, expected);
    assert.strictEqual(a.exact, all.exact);
    assert.strictEqual(a.count(), all.count());
    assert.deepStrictEqual(a.toUint8Array(), all.toUint8Array());
    assert.deepStrictEqual(b.toUint8Array(), before);
    // Keys can still be added.
    for (let i = 0; i < 300; i++) {
      a.add(`more ${i}`);
      all.add(`more ${i}`);
    }
    assert.deepStrictEqual(a.toUint8Array(), all.toUint8Array());
  }

  const sketch = progressive({ capacity: 10 }, 100);
  const bytes = sketch.toUint8Array();
  assert.strictEqual(sketch.merge(sketch), sketch);
  assert.deepStrictEqual(sketch.toUint8Array(), bytes);
  assert.throws(() => sketch.merge(new ProgressiveSketch({ seed: 1 })),
                { code: 'ERR_INVALID_ARG_VALUE' });
  for (const other of [{}, null, undefined, new HyperLogLog()]) {
    assert.throws(() => sketch.merge(other), { code: 'ERR_INVALID_ARG_TYPE' });
  }
}

{
  // ProgressiveSketch similarity().
  function similarity(a, b) {
    const result = a.similarity(b);
    assert.strictEqual(b.similarity(a), result);
    return result;
  }
  const empty = new ProgressiveSketch();
  assert.strictEqual(similarity(empty, new ProgressiveSketch()), 1);
  assert.strictEqual(similarity(empty, progressive({}, 10)), 0);
  assert.strictEqual(empty.similarity(empty), 1);
  // It is exact for exact sketches, also if the union is over the capacity.
  assert.strictEqual(similarity(progressive({ capacity: 100 }, 100),
                                progressive({ capacity: 100 }, 100, 50)),
                     50 / 150);
  // Sets of 20,000 keys each, with 10,000 in common.
  for (const capacity of [1024, 4096]) {
    const result = similarity(progressive({ capacity: 4096 }, 20000),
                              progressive({ capacity }, 20000, 10000));
    assert.ok(Math.abs(result - 1 / 3) < 4 * Math.sqrt(2 / 9 / capacity),
              `similarity ${result}`);
  }
  assert.strictEqual(similarity(progressive({ capacity: 64 }, 9000),
                                progressive({ capacity: 512 }, 9000)), 1);
  assert.strictEqual(similarity(progressive({ capacity: 64 }, 9000),
                                progressive({ capacity: 64 }, 9000, 9000)), 0);
  assert.throws(() => empty.similarity(new ProgressiveSketch({ seed: 1 })),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => empty.similarity({}), { code: 'ERR_INVALID_ARG_TYPE' });
}

{
  // ProgressiveSketch serialization.
  for (const keys of [0, 1, 15, 16, 17, 100, 101, 5000]) {
    const sketch = progressive({ capacity: 100 }, keys);
    const bytes = sketch.toUint8Array();
    assert.strictEqual(bytes.length, 16 + Math.min(keys, 100) * 8);
    const padded = Buffer.alloc(bytes.length + 1);
    padded.set(bytes, 1);
    for (const input of [bytes, padded.subarray(1)]) {
      const copy = ProgressiveSketch.fromUint8Array(input);
      assert.strictEqual(copy.capacity, 100);
      assert.strictEqual(copy.exact, sketch.exact);
      assert.strictEqual(copy.count(), sketch.count());
      assert.deepStrictEqual(copy.toUint8Array(), bytes);
      copy.add('x');
      assert.deepStrictEqual(sketch.toUint8Array(), bytes);
    }
  }

  const bytes = progressive({ capacity: 10 }, 100).toUint8Array();
  function invalid(change) {
    const copy = new Uint8Array(bytes);
    change(copy, new DataView(copy.buffer));
    assert.throws(() => ProgressiveSketch.fromUint8Array(copy),
                  { code: 'ERR_INVALID_ARG_VALUE' });
  }
  invalid((copy) => { copy[1] = 0x48; });
  invalid((copy) => { copy[2] = 2; });
  invalid((copy) => { copy[3] = 2; });
  // Hashes that are missing from a sketch that is not full, too many hashes,
  // and capacities that are out of range.
  invalid((copy, view) => view.setUint32(12, 11, true));
  invalid((copy, view) => view.setUint32(12, 9, true));
  invalid((copy, view) => view.setUint32(8, 9, true));
  invalid((copy, view) => {
    view.setUint32(8, 1, true);
    view.setUint32(12, 1, true);
  });
  invalid((copy, view) => {
    view.setUint32(8, 2 ** 24 + 1, true);
    view.setUint32(12, 2 ** 24 + 1, true);
  });
  // Hashes that are equal, or not in order.
  invalid((copy) => copy.copyWithin(24, 16, 24));
  invalid((copy) => copy.fill(0xff, 16, 24));
  assert.throws(
    () => ProgressiveSketch.fromUint8Array(Buffer.concat([bytes, bytes])),
    { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => ProgressiveSketch.fromUint8Array(null),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(
    () => ProgressiveSketch.fromUint8Array(new HyperLogLog().toUint8Array()),
    { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => HyperLogLog.fromUint8Array(bytes),
                { code: 'ERR_INVALID_ARG_VALUE' });
}

{
  // ProgressiveSketch inspection.
  const sketch = progressive({ capacity: 10 }, 3);
  assert.strictEqual(inspect(sketch),
                     'ProgressiveSketch { capacity: 10, size: 3, exact: true }');
  for (let i = 0; i < 100; i++) sketch.add(i);
  assert.strictEqual(
    inspect(sketch),
    'ProgressiveSketch { capacity: 10, size: 10, exact: false }');
  assert.strictEqual(inspect({ a: { b: sketch } }, { depth: 1 }),
                     '{ a: { b: [ProgressiveSketch] } }');
  assert.strictEqual(Object.prototype.toString.call(sketch),
                     '[object ProgressiveSketch]');
  assert.strictEqual(sketch[Symbol.iterator], undefined);
}
