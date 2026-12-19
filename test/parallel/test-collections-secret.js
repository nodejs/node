// Flags: --experimental-collections --no-warnings
'use strict';

require('../common');
const assert = require('node:assert');
const { test } = require('node:test');
const { inspect } = require('node:util');
const {
  BinaryFuseFilter,
  BloomFilter,
  CountingBloomFilter,
} = require('node:collections/filter');
const {
  CountMinSketch,
  HyperLogLog,
  ProgressiveSketch,
} = require('node:collections/sketch');

const secret = Uint8Array.from({ length: 16 }, (_, i) => 0xa0 + i);
const other = Uint8Array.from(secret);
other[15] ^= 1;

const keys = [];
for (let i = 0; i < 200; i++) keys.push(`key${i}`, i, BigInt(i));

function fill(structure) {
  for (const key of keys) structure.add(key);
  return structure;
}

// Each function creates a structure with the same keys, for some options.
const classes = [
  [BloomFilter, (options) =>
    fill(new BloomFilter({ expectedItems: 600, ...options }))],
  [CountingBloomFilter, (options) =>
    fill(new CountingBloomFilter({ expectedItems: 600, ...options }))],
  [BinaryFuseFilter, (options) => BinaryFuseFilter.from(keys, options)],
  [CountMinSketch, (options) =>
    fill(new CountMinSketch({ width: 300, ...options }))],
  [HyperLogLog, (options) =>
    fill(new HyperLogLog({ precision: 8, ...options }))],
  [ProgressiveSketch, (options) =>
    fill(new ProgressiveSketch({ capacity: 100, ...options }))],
];

for (const [Class, create] of classes) {
  const query = (structure, key) =>
    (structure.has?.(key) ?? structure.estimate?.(key) ?? structure.count());

  test(`${Class.name}: secret`, () => {
    const structure = create({ secret });
    assert.strictEqual(structure.seed, undefined);
    assert.strictEqual(create().seed, 0);
    assert.strictEqual(create({ seed: 7 }).seed, 7);
    for (const key of keys) assert.ok(query(structure, key));

    // The secret is copied, and can be given as any type of buffer.
    const mutable = Uint8Array.from([1, ...secret, 1]);
    const copied = create({ secret: mutable.subarray(1, 17) });
    mutable.fill(0);
    const bytes = structure.toUint8Array();
    assert.deepStrictEqual(copied.toUint8Array(), bytes);
    for (const same of [secret.buffer, Buffer.from(secret),
                        new Uint32Array(secret.buffer)]) {
      assert.deepStrictEqual(create({ secret: same }).toUint8Array(), bytes);
    }

    // It changes the hashes. The first 28 bytes include the header.
    for (const options of [{ secret: other }, { seed: 0 }]) {
      assert.notDeepStrictEqual(create(options).toUint8Array().subarray(28),
                                bytes.subarray(28));
    }
  });

  test(`${Class.name}: serializing with a secret`, () => {
    const structure = create({ secret });
    const bytes = structure.toUint8Array();
    assert.strictEqual(Buffer.from(bytes).indexOf(secret.subarray(0, 4)), -1);

    const copy = Class.fromUint8Array(bytes, { secret });
    assert.strictEqual(copy.seed, undefined);
    assert.deepStrictEqual(copy.toUint8Array(), bytes);
    for (const key of [...keys, 'absent', -1, 1.5]) {
      assert.strictEqual(query(copy, key), query(structure, key));
    }

    const invalid = (message) => ({ code: 'ERR_INVALID_ARG_VALUE', message });
    assert.throws(() => Class.fromUint8Array(bytes),
                  invalid(/needs the secret it was created with/));
    assert.throws(() => Class.fromUint8Array(bytes, {}),
                  invalid(/needs the secret it was created with/));
    assert.throws(() => Class.fromUint8Array(bytes, { secret: other }),
                  invalid(/was created with a different secret/));
    assert.throws(() => Class.fromUint8Array(create().toUint8Array(),
                                             { secret }),
                  invalid(/was not created with a secret/));
    assert.throws(() => Class.fromUint8Array(bytes, null),
                  { code: 'ERR_INVALID_ARG_TYPE' });

    const seeded = Class.fromUint8Array(create({ seed: 2 ** 32 - 1 })
      .toUint8Array());
    assert.strictEqual(seeded.seed, 2 ** 32 - 1);
  });

  test(`${Class.name}: invalid secrets`, () => {
    for (const value of [null, 'x'.repeat(16), 1, {}, [], new DataView(
      new ArrayBuffer(16))]) {
      assert.throws(() => create({ secret: value }),
                    { code: 'ERR_INVALID_ARG_TYPE' });
    }
    const detached = new Uint8Array(16);
    structuredClone(detached.buffer, { transfer: [detached.buffer] });
    for (const value of [new Uint8Array(0), new Uint8Array(15),
                         new Uint16Array(16), new ArrayBuffer(17), detached]) {
      assert.throws(() => create({ secret: value }),
                    { code: 'ERR_OUT_OF_RANGE' });
    }
    assert.throws(() => create({ secret, seed: 0 }),
                  { code: 'ERR_INVALID_ARG_VALUE' });
    for (const seed of [-1, 2 ** 32, 1.5]) {
      assert.throws(() => create({ seed }), { code: 'ERR_OUT_OF_RANGE' });
    }
    if (Class.prototype.merge === undefined) return;
    const structure = create({ secret });
    structure.merge(create({ secret: Buffer.from(secret) }));
    for (const options of [{ secret: other }, { seed: 0 }]) {
      assert.throws(() => structure.merge(create(options)),
                    { code: 'ERR_INVALID_ARG_VALUE' });
      assert.throws(() => create(options).merge(structure),
                    { code: 'ERR_INVALID_ARG_VALUE' });
    }
  });
}

test('secrets are not shown', () => {
  // 0xa0, as inspect() shows typed arrays and buffers.
  const shown = /160, 161|a0 a1/;
  for (const value of [secret, Buffer.from(secret)]) {
    assert.match(inspect(value), shown);
    for (const create of [
      () => new BloomFilter({ secret: value }),
      () => new BloomFilter({ secret: value, expectedItems: 1, bits: 1 }),
      () => new BloomFilter({ secret: value, falsePositiveRate: 0.1, bits: 1 }),
      () => new BloomFilter({ secret: value, expectedItems: 2 ** 40 }),
      () => new BloomFilter({ secret: value, expectedItems: 1, seed: 1 }),
      () => new CountMinSketch({ secret: value }),
      () => new CountMinSketch({ secret: value, epsilon: 0.1, width: 1 }),
      () => new CountMinSketch({ secret: value, width: 2 ** 30 }),
      () => new HyperLogLog({ secret: value.subarray(1) }),
    ]) {
      assert.throws(create, (error) => {
        assert.match(error.code, /^ERR_/);
        assert.doesNotMatch(inspect(error), shown);
        return true;
      });
    }
    const filter = new BloomFilter({ secret: value, expectedItems: 1 });
    assert.doesNotMatch(inspect(filter, { showHidden: true }), shown);
  }
});

test('HyperLogLog: reduce() keeps the secret', () => {
  const reduced = fill(new HyperLogLog({ precision: 8, secret })).reduce(6);
  assert.strictEqual(reduced.seed, undefined);
  assert.deepStrictEqual(
    reduced.toUint8Array(),
    fill(new HyperLogLog({ precision: 6, secret })).toUint8Array());
});

test('ProgressiveSketch: cutting the bytes of a sketch with a secret', () => {
  const bytes =
    fill(new ProgressiveSketch({ capacity: 100, secret })).toUint8Array();
  const cut = bytes.subarray(0, 16 + 50 * 8);
  assert.deepStrictEqual(
    ProgressiveSketch.fromUint8Array(cut, { secret }).toUint8Array(),
    fill(new ProgressiveSketch({ capacity: 50, secret })).toUint8Array());
  assert.throws(() => ProgressiveSketch.fromUint8Array(cut),
                { code: 'ERR_INVALID_ARG_VALUE' });
});
