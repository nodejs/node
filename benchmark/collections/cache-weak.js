'use strict';

// Measures the cost of remembering evicted entries with a WeakRef, and of
// reviving them, compared with a cache that forgets them.
//
// evict:  every set() adds a new key and evicts an entry.
// revive: every get() is for a key that has been evicted but whose value is
//         still alive. With weak: 'yes' it revives the entry. With weak: 'no' it
//         misses, and is followed by a set(), without the cost of loading the
//         value again.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['LRUCache', 'SieveCache'],
  op: ['evict', 'revive'],
  weak: ['no', 'yes'],
  capacity: [1000],
  n: [1e5],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

function main({ impl, op, weak, capacity, n }) {
  const Cache = require('node:collections/cache')[impl];
  const cache = new Cache({ capacity, weakCapacity: weak === 'yes' ? capacity : 0 });
  // Twice as many values as fit, all of them alive.
  const count = capacity * 2;
  const values = Array.from({ length: count }, (_, i) => ({ i }));
  for (let i = 0; i < count; i++) cache.set(i, values[i]);
  if (op === 'evict') {
    bench.start();
    for (let i = 0; i < n; i++) cache.set(count + i, values[i % count]);
    bench.end(n);
  } else {
    let missed = 0;
    bench.start();
    for (let i = 0; i < n; i++) {
      // The entry that was evicted first.
      const key = i % count;
      if (cache.get(key) === undefined) {
        cache.set(key, values[key]);
        missed++;
      }
    }
    bench.end(n);
    assert.strictEqual(missed, weak === 'yes' ? 0 : n);
  }
  assert.strictEqual(cache.size, capacity);
}
