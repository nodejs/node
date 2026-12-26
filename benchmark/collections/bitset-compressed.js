'use strict';

// Compares CompressedBitSet with BitSet and with a Set of numbers, for 100,000
// integers. They are the integers from 0 to 99,999 (dense), random ones up to
// 10,000,000 (sparse), random ones up to 2 ** 32 (scattered), or 100 ranges of
// 1,000 (ranges). A BitSet of scattered integers takes 512 MiB, so that is left
// out.
//
// add adds them in random order, and from() creates a set of them. has looks up
// integers of which half are members, and iterate visits all members.
// intersection combines the set with one of the same kind that has half of its
// members.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['CompressedBitSet', 'BitSet', 'Set'],
  op: ['add', 'from', 'has', 'iterate', 'intersection'],
  data: ['dense', 'sparse', 'scattered', 'ranges'],
  n: [1e6],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
  combinationFilter: ({ impl, data }) => impl !== 'BitSet' || data !== 'scattered',
});

const kSize = 100_000;

function createRandom() {
  let state = 1;
  return (n) => {
    state ^= state << 13;
    state ^= state >>> 17;
    state ^= state << 5;
    return Math.floor((state >>> 0) / 2 ** 32 * n);
  };
}

function createItems(data, random) {
  const items = [];
  for (let i = 0; i < kSize; i++) {
    switch (data) {
      case 'dense': items.push(i); break;
      case 'sparse': items.push(random(1e7)); break;
      case 'scattered': items.push(random(2 ** 32)); break;
      default: items.push(Math.floor(i / 1000) * 100_000 + i % 1000);
    }
  }
  for (let i = items.length - 1; i > 0; i--) {
    const j = random(i + 1);
    [items[i], items[j]] = [items[j], items[i]];
  }
  return items;
}

function main({ impl, op, data, n }) {
  const { BitSet, CompressedBitSet } = require('node:collections/bitset');
  const Class = { BitSet, CompressedBitSet, Set }[impl];
  const random = createRandom();
  const items = createItems(data, random);
  const rounds = Math.ceil(n / kSize);
  let count = 0;
  if (op === 'add') {
    bench.start();
    for (let r = 0; r < rounds; r++) {
      const set = new Class();
      for (let i = 0; i < kSize; i++) set.add(items[i]);
      count += set.size;
    }
    bench.end(rounds * kSize);
    assert.ok(count > 0);
    return;
  }
  if (op === 'from') {
    const create = impl === 'Set' ? (items) => new Set(items) : Class.from;
    bench.start();
    for (let r = 0; r < rounds; r++) count += create(items).size;
    bench.end(rounds * kSize);
    assert.ok(count > 0);
    return;
  }
  const set = new Class();
  for (let i = 0; i < kSize; i++) set.add(items[i]);
  if (op === 'has') {
    for (let i = 0; i < kSize; i += 2) items[i] = (items[i] + 1e6) % 2 ** 32;
    bench.start();
    for (let r = 0; r < rounds; r++) {
      for (let i = 0; i < kSize; i++) count += set.has(items[i]) ? 1 : 0;
    }
    bench.end(rounds * kSize);
  } else if (op === 'iterate') {
    bench.start();
    for (let r = 0; r < rounds; r++) {
      for (const value of set) count += value & 1;
    }
    bench.end(rounds * kSize);
  } else {
    const other = new Class();
    for (let i = 0; i < kSize; i += 2) other.add(items[i]);
    bench.start();
    for (let r = 0; r < rounds; r++) count += set.intersection(other).size;
    bench.end(rounds * kSize);
  }
  assert.ok(count > 0);
}
