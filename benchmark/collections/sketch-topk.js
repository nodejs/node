'use strict';

// Compares TopK with counting every key in a Map, and sorting it to find the
// most frequent ones. The stream has 200,000 distinct keys, which are about as
// frequent as each other (uniform), or of which the key of rank r has a frequency
// proportional to 1 / r (zipf). add adds n keys. top finds the 10 most frequent
// keys of a stream of n keys, n / 10,000 times.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['TopK', 'Map'],
  op: ['add', 'top'],
  stream: ['uniform', 'zipf'],
  capacity: [100, 10000],
  n: [1e6],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
  // A Map has no capacity.
  combinationFilter: ({ impl, capacity }) => impl === 'TopK' || capacity === 100,
});

const kDistinct = 200_000;

function createKeys(stream, n) {
  let state = 1;
  const random = () => {
    state ^= state << 13;
    state ^= state >>> 17;
    state ^= state << 5;
    return (state >>> 0) / 2 ** 32;
  };
  const names = [];
  for (let i = 0; i < kDistinct; i++) names.push(`key:${i}`);
  const keys = [];
  for (let i = 0; i < n; i++) {
    // kDistinct ** random() has a density proportional to 1 / r.
    const rank = stream === 'uniform' ?
      random() * kDistinct : kDistinct ** random() - 1;
    keys.push(names[Math.floor(rank)]);
  }
  return keys;
}

class MapCounter {
  counts = new Map();

  add(key) {
    this.counts.set(key, (this.counts.get(key) ?? 0) + 1);
  }

  top(n) {
    return [...this.counts].sort((a, b) => b[1] - a[1]).slice(0, n)
      .map(({ 0: key, 1: count }) => ({ key, count }));
  }
}

function main({ impl, op, stream, capacity, n }) {
  const { TopK } = require('node:collections/sketch');
  const counter = impl === 'Map' ? new MapCounter() : new TopK({ capacity });
  let sum = 0;
  if (op === 'add') {
    const keys = createKeys(stream, n);
    bench.start();
    for (let i = 0; i < n; i++) counter.add(keys[i]);
    bench.end(n);
    sum = counter.top(1)[0].count;
  } else {
    const keys = createKeys(stream, n);
    for (let i = 0; i < n; i++) counter.add(keys[i]);
    const calls = Math.ceil(n / 10_000);
    bench.start();
    for (let i = 0; i < calls; i++) sum += counter.top(10)[0].count;
    bench.end(calls);
  }
  assert.ok(sum > 0);
}
