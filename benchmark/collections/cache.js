'use strict';

// Compares LRUCache and SieveCache with the LRU cache that applications
// usually write on top of a Map, where a hit deletes and re-adds the key to
// move it to the end, and an eviction removes the first key.
//
// hit:  every get() finds its key.
// miss: every get() misses and is followed by a set() that evicts an entry.
// zipf: get() keys drawn from a Zipf distribution (s = 1) over 10 times as
//       many keys as fit in the cache, with a set() after each miss.
//
// The impls that end with Weight limit the total weight instead of the number
// of entries. As every entry has the same weight, they hold as many.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['Map', 'LRUCache', 'SieveCache', 'LRUCacheWeight', 'SieveCacheWeight'],
  op: ['hit', 'miss', 'zipf'],
  capacity: [100, 10000],
  n: [1e6],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

class MapLRU {
  constructor(capacity) {
    this.capacity = capacity;
    this.map = new Map();
  }

  get(key) {
    const map = this.map;
    const value = map.get(key);
    if (value !== undefined) {
      map.delete(key);
      map.set(key, value);
    }
    return value;
  }

  set(key, value) {
    const map = this.map;
    if (map.has(key)) {
      map.delete(key);
    } else if (map.size === this.capacity) {
      map.delete(map.keys().next().value);
    }
    map.set(key, value);
    return this;
  }
}

function create(impl, capacity) {
  const { LRUCache, SieveCache } = require('node:collections/cache');
  const weight = { maxWeight: capacity * 4, weigh: () => 4 };
  switch (impl) {
    case 'Map': return new MapLRU(capacity);
    case 'LRUCache': return new LRUCache({ capacity });
    case 'LRUCacheWeight': return new LRUCache(weight);
    case 'SieveCacheWeight': return new SieveCache(weight);
    default: return new SieveCache({ capacity });
  }
}

const kKeys = 1 << 16;

// A small deterministic PRNG, so that every implementation sees the same
// keys.
function makeRandom(seed) {
  return () => {
    seed = (seed * 1103515245 + 12345) & 0x7fffffff;
    return seed / 0x80000000;
  };
}

function zipfKeys(count) {
  const cdf = new Float64Array(count);
  let total = 0;
  for (let i = 0; i < count; i++) {
    total += 1 / (i + 1);
    cdf[i] = total;
  }
  const random = makeRandom(42);
  const keys = new Int32Array(kKeys);
  for (let i = 0; i < kKeys; i++) {
    const target = random() * total;
    let low = 0;
    let high = count - 1;
    while (low < high) {
      const mid = (low + high) >>> 1;
      if (cdf[mid] < target) low = mid + 1;
      else high = mid;
    }
    keys[i] = low;
  }
  return keys;
}

function main({ impl, op, capacity, n }) {
  const cache = create(impl, capacity);
  for (let i = 0; i < capacity; i++) cache.set(i, i);
  const mask = kKeys - 1;
  let hits = 0;
  if (op === 'hit') {
    const random = makeRandom(7);
    const keys = new Int32Array(kKeys);
    for (let i = 0; i < kKeys; i++) keys[i] = Math.floor(random() * capacity);
    bench.start();
    for (let i = 0; i < n; i++) {
      if (cache.get(keys[i & mask]) !== undefined) hits++;
    }
    bench.end(n);
    assert.strictEqual(hits, n);
  } else if (op === 'miss') {
    bench.start();
    for (let i = 0; i < n; i++) {
      const key = capacity + i;
      if (cache.get(key) === undefined) cache.set(key, i);
      else hits++;
    }
    bench.end(n);
    assert.strictEqual(hits, 0);
  } else {
    const keys = zipfKeys(capacity * 10);
    bench.start();
    for (let i = 0; i < n; i++) {
      const key = keys[i & mask];
      if (cache.get(key) === undefined) cache.set(key, key);
      else hits++;
    }
    bench.end(n);
    assert.ok(hits > 0);
  }
}
