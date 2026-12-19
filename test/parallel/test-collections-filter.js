// Flags: --experimental-collections
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { inspect } = require('node:util');

common.expectWarning(
  'ExperimentalWarning',
  'node:collections/filter is an experimental feature and might change at ' +
  'any time');

const {
  BinaryFuseFilter,
  BloomFilter,
  CountingBloomFilter,
} = require('node:collections/filter');

assert.throws(() => require('collections/filter'),
              { code: 'MODULE_NOT_FOUND' });

// Hashing is deterministic, so every rate measured here is the same on
// every run; the bounds leave room for the statistical spread anyway.
const n = 20000;
const members = Array.from({ length: n }, (_, i) => `member:${i}`);
const strangers = Array.from({ length: 5 * n }, (_, i) => `stranger:${i}`);

function measureRate(filter) {
  let positives = 0;
  for (const key of strangers) if (filter.has(key)) positives++;
  return positives / strangers.length;
}

const otherKeys = [0, 1, -1, 1.5, 2 ** 53, -(2 ** 60), Infinity, -Infinity,
                   NaN, 0n, 1n, -1n, 2n ** 100n, -(2n ** 100n), '', 'a',
                   'abcdefghijklmnopq', '\u{1F600}', new Uint8Array(0),
                   new Uint8Array([1, 2, 3]), new Uint16Array([1, 2, 3]),
                   new DataView(new ArrayBuffer(9)), Buffer.from('hello')];
const invalidKeys = [undefined, null, true, {}, [], Symbol('s'), () => {}];

for (const Filter of [BloomFilter, CountingBloomFilter]) {
  const name = Filter.name;
  const cells = Filter === BloomFilter ? 'bits' : 'counters';

  {
    // Sizing from expectedItems and falsePositiveRate.
    const filter = new Filter({ expectedItems: 1000 });
    assert.strictEqual(filter.hashes, 7);
    assert.ok(filter[cells] >= 9585 && filter[cells] <= 9585 + 32);
    assert.strictEqual(filter.seed, 0);
    const precise = new Filter({ expectedItems: 1000,
                                 falsePositiveRate: 0.0001 });
    assert.strictEqual(precise.hashes, 13);
    assert.ok(precise[cells] > 19000);

    // Explicit sizing; bits are rounded up to a multiple of 32 and counters
    // to a multiple of 2.
    const explicit = new Filter({ [cells]: 33, hashes: 3, seed: 5 });
    assert.strictEqual(explicit[cells], Filter === BloomFilter ? 64 : 34);
    assert.strictEqual(explicit.hashes, 3);
    assert.strictEqual(explicit.seed, 5);
  }

  {
    // Option validation.
    assert.throws(() => new Filter(), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => new Filter({}), { code: 'ERR_INVALID_ARG_VALUE' });
    assert.throws(() => new Filter({ expectedItems: 0 }),
                  { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => new Filter({ expectedItems: 1.5 }),
                  { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => new Filter({ expectedItems: '10' }),
                  { code: 'ERR_INVALID_ARG_TYPE' });
    for (const falsePositiveRate of [0, 1, -0.1, NaN]) {
      assert.throws(() => new Filter({ expectedItems: 10, falsePositiveRate }),
                    { code: 'ERR_OUT_OF_RANGE' });
    }
    assert.throws(() => new Filter({ expectedItems: 10, hashes: 3 }),
                  { code: 'ERR_INVALID_ARG_VALUE' });
    assert.throws(() => new Filter({ expectedItems: 10, [cells]: 10 }),
                  { code: 'ERR_INVALID_ARG_VALUE' });
    assert.throws(() => new Filter({ [cells]: 10, falsePositiveRate: 0.1,
                                     hashes: 1 }),
                  { code: 'ERR_INVALID_ARG_VALUE' });
    assert.throws(() => new Filter({ [cells]: 10 }),
                  { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => new Filter({ [cells]: 0, hashes: 1 }),
                  { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => new Filter({ [cells]: 2 ** 32 + 1, hashes: 1 }),
                  { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => new Filter({ [cells]: 10, hashes: 65 }),
                  { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => new Filter({ expectedItems: 1e9,
                                     falsePositiveRate: 1e-9 }),
                  { code: 'ERR_INVALID_ARG_VALUE' });
    assert.throws(() => new Filter({ expectedItems: 10, seed: -1 }),
                  { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => new Filter({ expectedItems: 10, seed: 2 ** 32 }),
                  { code: 'ERR_OUT_OF_RANGE' });
  }

  {
    // No false negatives, and the false positive rate is close to the
    // target.
    for (const falsePositiveRate of [0.1, 0.01, 0.001]) {
      const filter = new Filter({ expectedItems: n, falsePositiveRate });
      for (const key of members) assert.strictEqual(filter.add(key), filter);
      for (const key of members) assert.strictEqual(filter.has(key), true);
      const rate = measureRate(filter);
      assert.ok(rate < falsePositiveRate * 1.4,
                `${name} rate ${rate} for ${falsePositiveRate}`);
      assert.ok(rate > falsePositiveRate * 0.6,
                `${name} rate ${rate} for ${falsePositiveRate}`);
    }
  }

  {
    // Keys of every supported type; equal keys under SameValueZero are the
    // same key.
    const filter = new Filter({ expectedItems: 100,
                                falsePositiveRate: 1e-6 });
    for (const key of otherKeys) filter.add(key);
    for (const key of otherKeys) assert.strictEqual(filter.has(key), true);
    assert.strictEqual(filter.has(-0), true);
    assert.strictEqual(filter.has(Number('NaN')), true);
    assert.strictEqual(filter.has(new Float64Array([NaN])), false);
    assert.strictEqual(filter.has(Buffer.from([1, 2, 3])), true);
    assert.strictEqual(filter.has(new Uint8Array([1, 2, 3]).subarray(1)),
                       false);
    // Numbers, bigints, strings and bytes hash differently.
    assert.strictEqual(filter.has('1'), false);
    assert.strictEqual(filter.has(2n), false);
    assert.strictEqual(filter.has(new Uint8Array([1])), false);
    for (const key of invalidKeys) {
      assert.throws(() => filter.add(key), { code: 'ERR_INVALID_ARG_TYPE' });
      assert.throws(() => filter.has(key), { code: 'ERR_INVALID_ARG_TYPE' });
    }
  }

  {
    // The seed changes the hash functions.
    const a = new Filter({ [cells]: 1024, hashes: 3, seed: 1 });
    const b = new Filter({ [cells]: 1024, hashes: 3, seed: 2 });
    a.add('x');
    b.add('x');
    assert.notDeepStrictEqual(a.toUint8Array().subarray(12),
                              b.toUint8Array().subarray(12));
  }

  {
    // clear() and merge().
    const a = new Filter({ expectedItems: n });
    const b = new Filter({ expectedItems: n });
    const both = new Filter({ expectedItems: n });
    for (let i = 0; i < n; i++) {
      (i & 1 ? a : b).add(members[i]);
      both.add(members[i]);
    }
    assert.strictEqual(a.merge(b), a);
    assert.deepStrictEqual(a.toUint8Array(), both.toUint8Array());
    a.clear();
    for (const key of members) assert.strictEqual(a.has(key), false);
    assert.throws(() => a.merge(new Filter({ expectedItems: 10 })),
                  { code: 'ERR_INVALID_ARG_VALUE' });
    assert.throws(() => a.merge(new Filter({ expectedItems: n, seed: 1 })),
                  { code: 'ERR_INVALID_ARG_VALUE' });
    assert.throws(() => a.merge({}), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => a.merge(null), { code: 'ERR_INVALID_ARG_TYPE' });
    const Other = Filter === BloomFilter ? CountingBloomFilter : BloomFilter;
    assert.throws(() => a.merge(new Other({ expectedItems: n })),
                  { code: 'ERR_INVALID_ARG_TYPE' });
  }

  {
    // Serialization.
    const filter = new Filter({ expectedItems: 1000, seed: 77 });
    for (let i = 0; i < 1000; i++) filter.add(members[i]);
    const bytes = filter.toUint8Array();
    assert.ok(bytes instanceof Uint8Array);
    const copy = Filter.fromUint8Array(bytes);
    assert.ok(copy instanceof Filter);
    assert.strictEqual(copy[cells], filter[cells]);
    assert.strictEqual(copy.hashes, filter.hashes);
    assert.strictEqual(copy.seed, 77);
    assert.deepStrictEqual(copy.toUint8Array(), bytes);
    for (let i = 0; i < 1000; i++) assert.strictEqual(copy.has(members[i]), true);
    // The copy is independent.
    copy.add('only in copy');
    assert.strictEqual(filter.has('only in copy'), false);
    // From a Buffer, at an offset into a larger buffer.
    const padded = Buffer.alloc(bytes.length + 3);
    padded.set(bytes, 3);
    assert.deepStrictEqual(
      Filter.fromUint8Array(padded.subarray(3)).toUint8Array(), bytes);
    // Invalid input.
    assert.throws(() => Filter.fromUint8Array([...bytes]),
                  { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => Filter.fromUint8Array(bytes.subarray(0, 20)),
                  { code: 'ERR_INVALID_ARG_VALUE' });
    assert.throws(() => Filter.fromUint8Array(new Uint8Array(4)),
                  { code: 'ERR_INVALID_ARG_VALUE' });
    for (const [index, value] of [[0, 0], [1, 0x46], [2, 2], [3, 0]]) {
      const corrupt = new Uint8Array(bytes);
      corrupt[index] = value;
      assert.throws(() => Filter.fromUint8Array(corrupt),
                    { code: 'ERR_INVALID_ARG_VALUE' });
    }
    const Other = Filter === BloomFilter ? CountingBloomFilter : BloomFilter;
    assert.throws(() => Other.fromUint8Array(bytes),
                  { code: 'ERR_INVALID_ARG_VALUE' });
  }

  {
    // Filters are not iterable: they do not store their keys.
    const filter = new Filter({ expectedItems: 10 });
    assert.strictEqual(filter[Symbol.iterator], undefined);
    assert.strictEqual(filter.size, undefined);
    assert.strictEqual(Object.prototype.toString.call(filter),
                       `[object ${name}]`);
    assert.strictEqual(
      inspect(new Filter({ [cells]: 64, hashes: 3 })),
      `${name} { ${cells}: 64, hashes: 3 }`);
    assert.strictEqual(inspect({ a: { b: filter } }, { depth: 1 }),
                       `{ a: { b: [${name}] } }`);
  }
}

{
  // BloomFilter.estimateSize()
  const filter = new BloomFilter({ expectedItems: n });
  assert.strictEqual(filter.estimateSize(), 0);
  for (const count of [100, 1000, n]) {
    for (let i = 0; i < count; i++) filter.add(members[i]);
    const estimate = filter.estimateSize();
    assert.ok(Math.abs(estimate - count) < count * 0.05,
              `estimate ${estimate} for ${count}`);
  }
  // Adding a key again does not change the estimate.
  filter.add(members[0]);
  assert.ok(Math.abs(filter.estimateSize() - n) < n * 0.05);
  const full = new BloomFilter({ bits: 32, hashes: 1 });
  for (let i = 0; i < 1000; i++) full.add(i);
  assert.strictEqual(full.estimateSize(), Infinity);
}

{
  // CountingBloomFilter.delete()
  const filter = new CountingBloomFilter({ expectedItems: n });
  for (const key of members) filter.add(key);
  assert.strictEqual(filter.delete('never added, definitely absent'), false);
  for (let i = 0; i < n / 2; i++) {
    assert.strictEqual(filter.delete(members[i]), true);
  }
  // No false negatives for the keys that remain.
  for (let i = n / 2; i < n; i++) {
    assert.strictEqual(filter.has(members[i]), true);
  }
  // Deleted keys are gone, apart from false positives.
  let positives = 0;
  for (let i = 0; i < n / 2; i++) if (filter.has(members[i])) positives++;
  assert.ok(positives / (n / 2) < 0.013, `${positives}`);
  for (let i = n / 2; i < n; i++) filter.delete(members[i]);
  assert.deepStrictEqual(filter.toUint8Array(),
                         new CountingBloomFilter({ expectedItems: n })
                           .toUint8Array());

  // A key added several times needs as many deletes.
  const repeated = new CountingBloomFilter({ expectedItems: 100 });
  repeated.add('x').add('x');
  assert.strictEqual(repeated.delete('x'), true);
  assert.strictEqual(repeated.has('x'), true);
  assert.strictEqual(repeated.delete('x'), true);
  assert.strictEqual(repeated.has('x'), false);
  assert.strictEqual(repeated.delete('x'), false);

  // Counters saturate at 15 and then stay, so the key is never lost.
  const saturated = new CountingBloomFilter({ counters: 64, hashes: 2 });
  for (let i = 0; i < 20; i++) saturated.add('y');
  for (let i = 0; i < 20; i++) saturated.delete('y');
  assert.strictEqual(saturated.has('y'), true);

  // merge() adds counts, saturating at 15.
  const a = new CountingBloomFilter({ counters: 64, hashes: 2 });
  const b = new CountingBloomFilter({ counters: 64, hashes: 2 });
  for (let i = 0; i < 10; i++) {
    a.add('z');
    b.add('z');
  }
  a.add('w');
  b.add('v');
  a.merge(b);
  assert.strictEqual(a.has('v'), true);
  assert.strictEqual(a.has('w'), true);
  assert.strictEqual(a.delete('v'), true);
  assert.strictEqual(a.has('v'), false);
  for (let i = 0; i < 20; i++) a.delete('z');
  assert.strictEqual(a.has('z'), true);
}

{
  // BinaryFuseFilter
  const filter = BinaryFuseFilter.from(members);
  assert.strictEqual(filter.size, n);
  for (const key of members) assert.strictEqual(filter.has(key), true);
  const rate = measureRate(filter);
  // The expected rate is 1/256, about 0.39%.
  assert.ok(rate > 0.002 && rate < 0.006, `${rate}`);
  // About 9 bits per key.
  const bytes = filter.toUint8Array();
  assert.ok(bytes.length * 8 / n < 10, `${bytes.length}`);

  // Serialization.
  const copy = BinaryFuseFilter.fromUint8Array(bytes);
  assert.strictEqual(copy.size, n);
  assert.deepStrictEqual(copy.toUint8Array(), bytes);
  for (const key of members) assert.strictEqual(copy.has(key), true);
  assert.strictEqual(measureRate(copy), rate);
  assert.throws(() => BinaryFuseFilter.fromUint8Array(bytes.subarray(1)),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => BinaryFuseFilter.fromUint8Array(bytes.subarray(0, 30)),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => BinaryFuseFilter.fromUint8Array('x'),
                { code: 'ERR_INVALID_ARG_TYPE' });
  const corrupt = new Uint8Array(bytes);
  corrupt[8] = 3; // A segment length that is not a power of two.
  assert.throws(() => BinaryFuseFilter.fromUint8Array(corrupt),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => BloomFilter.fromUint8Array(bytes),
                { code: 'ERR_INVALID_ARG_VALUE' });

  // Construction is deterministic.
  assert.deepStrictEqual(BinaryFuseFilter.from(members).toUint8Array(),
                         bytes);

  // Duplicate keys, including equal keys under SameValueZero.
  const duplicates = BinaryFuseFilter.from(
    [...members.slice(0, 1000), ...members.slice(0, 500), 0, -0, NaN, NaN]);
  assert.strictEqual(duplicates.size, 1002);
  for (let i = 0; i < 1000; i++) {
    assert.strictEqual(duplicates.has(members[i]), true);
  }
  assert.strictEqual(duplicates.has(-0), true);
  assert.strictEqual(duplicates.has(NaN), true);

  // Small and empty filters, and keys of every type.
  for (let size = 0; size <= 40; size++) {
    const keys = otherKeys.slice(0, size);
    while (keys.length < size) keys.push(keys.length * 1000);
    const small = BinaryFuseFilter.from(keys);
    assert.strictEqual(small.size, size);
    for (const key of keys) assert.strictEqual(small.has(key), true);
    const roundTrip = BinaryFuseFilter.fromUint8Array(small.toUint8Array());
    for (const key of keys) assert.strictEqual(roundTrip.has(key), true);
  }
  const empty = BinaryFuseFilter.from([]);
  assert.strictEqual(empty.size, 0);
  for (const key of strangers.slice(0, 1000)) {
    assert.strictEqual(empty.has(key), false);
  }

  // Any iterable works.
  const fromSet = BinaryFuseFilter.from(new Set(['a', 'b']));
  assert.strictEqual(fromSet.size, 2);
  assert.strictEqual(fromSet.has('a'), true);

  for (const key of invalidKeys) {
    assert.throws(() => filter.has(key), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => BinaryFuseFilter.from([key]),
                  { code: 'ERR_INVALID_ARG_TYPE' });
  }
  assert.throws(() => BinaryFuseFilter.from(1), TypeError);
  assert.throws(() => new BinaryFuseFilter(), {
    code: 'ERR_ILLEGAL_CONSTRUCTOR',
  });

  assert.strictEqual(filter[Symbol.iterator], undefined);
  assert.strictEqual(Object.prototype.toString.call(filter),
                     '[object BinaryFuseFilter]');
  assert.strictEqual(inspect(filter), `BinaryFuseFilter { size: ${n} }`);
}

{
  // Small filters have about the false positive rate that they were created
  // for. The hashes are deterministic, so the counts are too.
  const options = { expectedItems: 10, falsePositiveRate: 1e-4 };
  for (const Class of [BloomFilter, CountingBloomFilter]) {
    let falsePositives = 0;
    for (let seed = 0; seed < 100; seed++) {
      const filter = new Class({ ...options, seed });
      for (let i = 0; i < 10; i++) filter.add(i);
      for (let i = 0; i < 5000; i++) if (filter.has(1000 + i)) falsePositives++;
    }
    // 50 are expected of 500,000.
    assert.ok(falsePositives < 150, `${falsePositives} false positives`);
  }
}
