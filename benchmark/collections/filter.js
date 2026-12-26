'use strict';

// Compares BloomFilter, CountingBloomFilter and BinaryFuseFilter with a
// Set of strings, the exact structure people use for membership today.
// add adds `size` keys (for BinaryFuseFilter, which is immutable, this is
// BinaryFuseFilter.from()), has looks up keys, half of which were added.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['Set', 'BloomFilter', 'CountingBloomFilter', 'BinaryFuseFilter'],
  op: ['add', 'has'],
  size: [1000, 100000],
  n: [1e6],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

function build(impl, keys) {
  const {
    BinaryFuseFilter,
    BloomFilter,
    CountingBloomFilter,
  } = require('node:collections/filter');
  const expectedItems = keys.length;
  let filter;
  switch (impl) {
    case 'Set':
      filter = new Set();
      break;
    case 'BloomFilter':
      filter = new BloomFilter({ expectedItems });
      break;
    case 'CountingBloomFilter':
      filter = new CountingBloomFilter({ expectedItems });
      break;
    default:
      return BinaryFuseFilter.from(keys);
  }
  for (let i = 0; i < keys.length; i++) filter.add(keys[i]);
  return filter;
}

function main({ impl, op, size, n }) {
  const keys = [];
  for (let i = 0; i < size; i++) keys.push(`user:${i}:${i * 7919}`);
  let count = 0;
  if (op === 'add') {
    const rounds = Math.max(1, Math.round(n / size / 10));
    bench.start();
    for (let r = 0; r < rounds; r++) count += build(impl, keys).has(keys[0]);
    bench.end(rounds * size);
  } else {
    const filter = build(impl, keys);
    const probes = [];
    for (let i = 0; i < size; i++) {
      probes.push(i & 1 ? keys[i] : `user:${i}:${i * 7919}x`);
    }
    bench.start();
    for (let i = 0; i < n; i++) {
      if (filter.has(probes[i % size])) count++;
    }
    bench.end(n);
  }
  assert.ok(count >= 0);
}
