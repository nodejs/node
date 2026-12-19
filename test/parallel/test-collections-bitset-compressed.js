// Flags: --experimental-collections --no-warnings
'use strict';

require('../common');
const assert = require('node:assert');
const { inspect } = require('node:util');

const { BitSet, CompressedBitSet } = require('node:collections/bitset');

const max = 2 ** 32 - 1;

let state = 1;
function random(n) {
  state ^= state << 13;
  state ^= state >>> 17;
  state ^= state << 5;
  return Math.floor((state >>> 0) / 2 ** 32 * n);
}

// assert.deepStrictEqual() is slow for large arrays.
function assertMembers(set, expected) {
  assert.strictEqual(set.size, expected.length);
  let i = 0;
  for (const value of set) {
    if (value !== expected[i]) assert.strictEqual(value, expected[i]);
    i++;
  }
  assert.strictEqual(i, expected.length);
}

// Asserts that bytes, cut or extended to a length, are not a valid set.
function assertInvalid(bytes, length) {
  const copy = new Uint8Array(length);
  copy.set(bytes.subarray(0, length));
  assert.throws(() => CompressedBitSet.fromUint8Array(copy),
                { code: 'ERR_INVALID_ARG_VALUE' });
}

{
  // Empty set.
  const set = new CompressedBitSet();
  assert.strictEqual(set.size, 0);
  assert.strictEqual(set.has(0), false);
  assert.strictEqual(set.delete(0), false);
  assert.deepStrictEqual([...set], []);
  assert.strictEqual(set.nextSetBit(0), -1);
  assert.strictEqual(set.previousSetBit(100), -1);
  assert.strictEqual(set.nextClearBit(0), 0);
  assert.strictEqual(set.optimize(), set);
  assert.strictEqual(set.isSubsetOf(set), true);
  assert.strictEqual(set.isDisjointFrom(set), true);
  assert.strictEqual(CompressedBitSet.fromUint8Array(set.toUint8Array()).size, 0);
  assert.deepStrictEqual([...CompressedBitSet.from([])], []);
}

{
  // It has all methods of a BitSet.
  for (const key of Reflect.ownKeys(BitSet.prototype)) {
    assert.ok(Object.hasOwn(CompressedBitSet.prototype, key), String(key));
  }
}

{
  // add(), delete(), has() and toggle().
  const set = new CompressedBitSet();
  assert.strictEqual(set.add(5), set);
  assert.strictEqual(set.add(5), set);
  set.add(max).add(65536).add(0).add(65535).add(3e9);
  assert.strictEqual(set.size, 6);
  assert.deepStrictEqual([...set], [0, 5, 65535, 65536, 3e9, max]);
  assert.strictEqual(set.has(max), true);
  assert.strictEqual(set.has(max - 1), false);
  assert.strictEqual(set.has(65537), false);
  assert.strictEqual(set.delete(65536), true);
  assert.strictEqual(set.delete(65536), false);
  assert.strictEqual(set.toggle(5), false);
  assert.strictEqual(set.toggle(6), true);
  assert.strictEqual(set.toggle(2e9), true);
  assert.deepStrictEqual([...set], [0, 6, 65535, 2e9, 3e9, max]);
  assert.strictEqual(set.nextClearBit(max), -1);
  assert.strictEqual(set.nextSetBit(max + 1), -1);
  assert.strictEqual(set.nextClearBit(max + 1), -1);
  assert.strictEqual(set.previousSetBit(2 ** 40), max);
  assert.strictEqual(set.previousSetBit(-1), -1);
  set.clear();
  assert.strictEqual(set.size, 0);
  assert.strictEqual(set.has(0), false);
  assert.deepStrictEqual([...set.add(1)], [1]);

  // from() sorts, and ignores integers that occur more than once.
  assert.deepStrictEqual([...CompressedBitSet.from([9, max, 0, 9, 70000, 0])],
                         [0, 9, 70000, max]);
  const items = Array.from({ length: 1000 }, () => random(2 ** 32));
  assert.deepStrictEqual([...CompressedBitSet.from(items)],
                         [...new Set(items)].sort((a, b) => a - b));
}

{
  // Validation.
  const set = CompressedBitSet.from([1]);
  for (const value of [-1, 1.5, 2 ** 32, NaN, Infinity, '1', 1n, null,
                       undefined, { valueOf() { return 1; } }]) {
    assert.strictEqual(set.has(value), false);
    assert.strictEqual(set.delete(value), false);
    const code = typeof value === 'number' ?
      'ERR_OUT_OF_RANGE' : 'ERR_INVALID_ARG_TYPE';
    assert.throws(() => set.add(value), { code });
    assert.throws(() => set.toggle(value), { code });
    assert.throws(() => CompressedBitSet.from([value]), { code });
  }
}

{
  // A block is stored in another way as it gets more or fewer members. Compare
  // with a BitSet, adding members in ascending, descending and random order.
  const orders = [
    (i) => i,
    (i) => 65535 - i,
    (i) => (i * 40503) & 0xffff,
    (i) => (i * 2) & 0xffff,
  ];
  for (const order of orders) {
    const set = new CompressedBitSet();
    const expected = new BitSet();
    const check = () => assertMembers(set, [...expected]);
    const base = 7 * 65536;
    for (let i = 0; i < 65536; i++) {
      const index = base + order(i);
      set.add(index);
      expected.add(index);
      if (i === 4095 || i === 4096 || i === 20000) check();
    }
    check();
    for (let i = 0; i < 65536; i++) {
      const index = base + order((i * 5) & 0xffff);
      assert.strictEqual(set.delete(index), expected.delete(index));
      if (i === 100 || i === 40000 || i === 62000 || i === 65000) check();
    }
    check();
  }
}

{
  // Ranges.
  const set = new CompressedBitSet();
  assert.strictEqual(set.addRange(10, 10), set);
  assert.strictEqual(set.size, 0);
  set.addRange(0, 2 ** 32);
  assert.strictEqual(set.size, 2 ** 32);
  assert.strictEqual(set.nextClearBit(0), -1);
  assert.strictEqual(set.nextClearBit(max), -1);
  assert.strictEqual(set.previousSetBit(max), max);
  assert.match(inspect(set), /^CompressedBitSet\(4294967296\) \[\n/);
  assert.strictEqual(set.delete(3e9), true);
  assert.strictEqual(set.nextClearBit(5), 3e9);
  set.deleteRange(100, 4e9);
  assert.strictEqual(set.size, 100 + 2 ** 32 - 4e9);
  assert.strictEqual(set.nextSetBit(100), 4e9);
  assert.strictEqual(set.previousSetBit(4e9 - 1), 99);
  set.deleteRange(0, 2 ** 32);
  assert.strictEqual(set.size, 0);
  assert.throws(() => set.addRange(2, 1), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => set.addRange(0, 2 ** 32 + 1), { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => set.deleteRange(-1, 1), { code: 'ERR_OUT_OF_RANGE' });
}

{
  // Ranges that cover several blocks, with and without other blocks before,
  // in and after them.
  const size = 12 * 65536;
  for (let round = 0; round < 40; round++) {
    const set = new CompressedBitSet();
    const expected = new BitSet(size);
    for (let i = 0; i < 6; i++) {
      const index = random(size);
      set.add(index);
      expected.add(index);
    }
    for (let i = 0; i < 6; i++) {
      // Often start and end between two blocks.
      const [start, end] = [0, 0]
        .map(() => random(13) * 65536 + (random(2) === 0 ? 0 : random(65536)))
        .map((index) => Math.min(index, size))
        .sort((a, b) => a - b);
      const method = random(2) === 0 ? 'addRange' : 'deleteRange';
      set[method](start, end);
      expected[method](start, end);
      assert.strictEqual(set.size, expected.size);
      assert.strictEqual(set.symmetricDifference(
        CompressedBitSet.fromUint8Array(set.toUint8Array())).size, 0);
      // Compare where members start and end, as there are many of them.
      for (let index = 0; index !== -1;) {
        const next = expected.nextSetBit(index);
        assert.strictEqual(set.nextSetBit(index), next);
        if (next === -1) break;
        index = expected.nextClearBit(next);
        // A BitSet has no end, but this set has no members from size on.
        assert.strictEqual(set.nextClearBit(next), index);
      }
    }
  }
}

// Creates a set and a BitSet with the same members, in which each block has
// members of another kind.
function createRandom() {
  const set = new CompressedBitSet();
  const expected = new BitSet();
  for (let block = 0; block < 5; block++) {
    const base = block * 65536;
    switch (random(6)) {
      case 0:
        break;
      case 1:
      case 2: {
        const count = random(2) === 0 ? 100 : 20000;
        for (let i = 0; i < count; i++) {
          const index = base + random(65536);
          set.add(index);
          expected.add(index);
        }
        break;
      }
      case 3:
        set.addRange(base, base + 65536);
        expected.addRange(base, base + 65536);
        break;
      default: {
        const count = random(2) === 0 ? 5 : 2500;
        for (let i = 0; i < count; i++) {
          const start = base + random(65536);
          const end = start + random(100000 / count);
          set.addRange(start, end);
          expected.addRange(start, end);
        }
      }
    }
  }
  if (random(3) === 0) set.optimize();
  return [set, expected];
}

{
  // Operations on every combination of kinds of blocks, compared with a BitSet.
  const operations =
    ['union', 'intersection', 'difference', 'symmetricDifference'];
  for (let round = 0; round < 30; round++) {
    const [a, expectedA] = createRandom();
    const [b, expectedB] = createRandom();
    const membersA = [...expectedA];
    assertMembers(a, membersA);
    for (const operation of operations) {
      const expected = [...expectedA[operation](expectedB)];
      const result = a[operation](b);
      assert.ok(result instanceof CompressedBitSet);
      assertMembers(result, expected);
      // The result does not share blocks with the sets.
      result.addRange(0, 10).deleteRange(10, 400000);
      const copy = CompressedBitSet.fromUint8Array(a.toUint8Array());
      assertMembers(copy, membersA);
      assert.strictEqual(copy[`${operation}With`](b), copy);
      assertMembers(copy, expected);
      copy.addRange(0, 10).deleteRange(10, 400000);
    }
    assertMembers(a, membersA);
    assertMembers(b, [...expectedB]);
    const common = expectedA.intersection(expectedB);
    assert.strictEqual(a.intersectionSize(b), common.size);
    assert.strictEqual(a.isDisjointFrom(b), common.size === 0);
    assert.strictEqual(a.isSubsetOf(b), expectedA.isSubsetOf(expectedB));
    assert.strictEqual(a.isSupersetOf(b), expectedA.isSupersetOf(expectedB));
    assert.strictEqual(a.intersection(b).isSubsetOf(a), true);
    assert.strictEqual(a.isSupersetOf(a.intersection(b)), true);

    for (let i = 0; i < 1000; i++) {
      const index = random(5 * 65536);
      assert.strictEqual(a.has(index), expectedA.has(index));
      for (const method of ['nextSetBit', 'previousSetBit', 'nextClearBit']) {
        assert.strictEqual(a[method](index), expectedA[method](index));
      }
      assert.strictEqual(a.toggle(index), expectedA.toggle(index));
      if (i % 100 === 0) {
        const end = index + random(100000);
        const method = i % 200 === 0 ? 'addRange' : 'deleteRange';
        a[method](index, end);
        expectedA[method](index, end);
      }
    }
    assertMembers(a, [...expectedA]);
    a.optimize();
    assertMembers(a, [...expectedA]);
  }

  // A set can be combined with itself.
  const set = CompressedBitSet.from([1, 2, 70000]).addRange(2e5, 3e5);
  assert.strictEqual(set.unionWith(set).size, 100003);
  assert.strictEqual(set.intersectionWith(set).size, 100003);
  assert.strictEqual(set.symmetricDifferenceWith(set).size, 0);

  for (const other of [undefined, null, new Set(), new BitSet(), [1]]) {
    for (const operation of [...operations, 'unionWith', 'isSubsetOf',
                             'isSupersetOf', 'isDisjointFrom',
                             'intersectionSize']) {
      assert.throws(() => set[operation](other),
                    { code: 'ERR_INVALID_ARG_TYPE' });
    }
  }
}

{
  // Iteration, which is live.
  const set = CompressedBitSet.from([1, 5, 70000]);
  assert.deepStrictEqual([...set.keys()], [1, 5, 70000]);
  assert.deepStrictEqual([...set.entries()], [[1, 1], [5, 5], [70000, 70000]]);
  assert.strictEqual(CompressedBitSet.prototype[Symbol.iterator],
                     CompressedBitSet.prototype.values);
  assert.strictEqual(CompressedBitSet.prototype.keys,
                     CompressedBitSet.prototype.values);
  for (const base of [CompressedBitSet.from([10, 20, 30]),
                      new CompressedBitSet().addRange(10, 1000),
                      CompressedBitSet.from(Array.from({ length: 9000 },
                                                       (_, i) => i * 3 + 10))]) {
    const iterator = base.values();
    assert.strictEqual(iterator.next().value, 10);
    const second = base.nextSetBit(11);
    base.delete(second);
    base.add(5).add(second + 1).add(1e6);
    assert.strictEqual(iterator.next().value, second + 1);
    base.deleteRange(0, 1e6);
    assert.strictEqual(iterator.next().value, 1e6);
    base.add(max);
    assert.strictEqual(iterator.next().value, max);
    assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });
    base.add(max - 1);
    assert.deepStrictEqual(iterator.next(), { value: undefined, done: true });
  }

  const thisArg = {};
  const visited = [];
  set.forEach(function(value, key, object) {
    assert.strictEqual(this, thisArg);
    assert.strictEqual(value, key);
    assert.strictEqual(object, set);
    visited.push(value);
    if (value === 1) set.delete(5);
    if (value === 1) set.add(6);
    if (value === 70000) set.clear();
  }, thisArg);
  assert.deepStrictEqual(visited, [1, 6, 70000]);
  assert.throws(() => set.forEach(), { code: 'ERR_INVALID_ARG_TYPE' });
}

{
  // The serialized form is the portable format for Roaring bitmaps. These bytes
  // are the same as from CRoaring.
  const hex = (set) => Buffer.from(set.toUint8Array()).toString('hex');
  const small = CompressedBitSet.from([1, 2, 70000]);
  assert.strictEqual(
    hex(small),
    '3a30000002000000' + // Cookie and number of blocks
    '0000010001000000' + // Keys, and sizes - 1
    '180000001c000000' + // Positions
    '010002007011'); // Members
  const ranges = new CompressedBitSet().addRange(10, 1010).add(65536 + 7);
  assert.strictEqual(
    hex(ranges),
    '3b30010001' + // Cookie, number of blocks - 1, and which ones have runs
    '0000e70301000000' +
    '01000a00e703' + // Number of runs, first member, length - 1
    '0700');
  const large = CompressedBitSet.from(
    Array.from({ length: 5000 }, (_, i) => i * 2));
  assert.strictEqual(large.toUint8Array().length, 16 + 8192);
  assert.strictEqual(hex(large).slice(32, 40), '55555555');

  for (const set of [small, ranges, large]) {
    const bytes = set.toUint8Array();
    assertMembers(CompressedBitSet.fromUint8Array(bytes), [...set]);
    assertMembers(CompressedBitSet.fromUint8Array(Buffer.from(bytes)), [...set]);
    for (let length = 0; length < Math.min(bytes.length, 100); length++) {
      assertInvalid(bytes, length);
    }
    assertInvalid(bytes, bytes.length - 1);
    assertInvalid(bytes, bytes.length + 1);
    const otherCookie = bytes.slice();
    otherCookie[0]++;
    assertInvalid(otherCookie, bytes.length);
    // Changed bytes throw this error or give a valid set.
    for (let i = 0; i < 2000; i++) {
      const copy = bytes.slice();
      copy[random(Math.min(copy.length, 60))] = random(256);
      let read;
      try {
        read = CompressedBitSet.fromUint8Array(copy);
      } catch (error) {
        assert.strictEqual(error.code, 'ERR_INVALID_ARG_VALUE');
        continue;
      }
      const members = [...read];
      assert.strictEqual(members.length, read.size);
      for (let j = 1; j < members.length; j++) {
        if (members[j] <= members[j - 1]) assert.fail('not in order');
      }
    }
  }
  // Runs that touch are valid, and are joined.
  const touching =
    Buffer.from('3b300000010000020002000000000001000100', 'hex');
  assert.deepStrictEqual([...CompressedBitSet.fromUint8Array(touching)],
                         [0, 1, 2]);
  for (const bytes of [undefined, null, 'a', [1], new ArrayBuffer(8)]) {
    assert.throws(() => CompressedBitSet.fromUint8Array(bytes),
                  { code: 'ERR_INVALID_ARG_TYPE' });
  }

  // optimize() finds ranges in a bitmap.
  const bitmap = new CompressedBitSet();
  for (let i = 0; i < 30000; i++) bitmap.add((i * 7919) % 30000);
  assert.strictEqual(bitmap.toUint8Array().length, 16 + 8192);
  assert.strictEqual(bitmap.optimize().toUint8Array().length, 15);
  assertMembers(bitmap, Array.from({ length: 30000 }, (_, i) => i));
}

{
  // Inspection.
  const set = CompressedBitSet.from([1, 5, 70000]);
  assert.strictEqual(inspect(set), 'CompressedBitSet(3) [ 1, 5, 70000 ]');
  assert.strictEqual(inspect(set, { maxArrayLength: 1 }),
                     'CompressedBitSet(3) [ 1, ... 2 more items ]');
  assert.strictEqual(inspect({ a: { b: set } }, { depth: 1 }),
                     '{ a: { b: [CompressedBitSet] } }');
  assert.strictEqual(inspect(set, { depth: null }),
                     'CompressedBitSet(3) [ 1, 5, 70000 ]');
  assert.strictEqual(Object.prototype.toString.call(set),
                     '[object CompressedBitSet]');
  assert.strictEqual(Object.prototype.toString.call(set.values()),
                     '[object CompressedBitSet Iterator]');
}
