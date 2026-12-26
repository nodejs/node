'use strict';

// Compares Counter with the Map<K, number> that applications write today.
// add counts n keys drawn from `size` distinct keys. mostCommon finds the
// `top` keys with the highest counts; the Map baseline sorts all entries.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['Map', 'Counter'],
  op: ['add', 'mostCommon'],
  size: [16, 65536],
  top: [10],
  n: [1e6],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

class MapCounter {
  constructor() {
    this.map = new Map();
  }

  add(key) {
    this.map.set(key, (this.map.get(key) ?? 0) + 1);
  }

  mostCommon(top) {
    return [...this.map].sort((a, b) => b[1] - a[1]).slice(0, top);
  }
}

function main({ impl, op, size, top, n }) {
  const { Counter } = require('node:collections/multimap');
  const counter = impl === 'Map' ? new MapCounter() : new Counter();
  const keys = [];
  for (let i = 0; i < size; i++) keys.push(`key${i}`);
  let sum = 0;
  if (op === 'add') {
    bench.start();
    for (let i = 0; i < n; i++) counter.add(keys[(i * 7919) % size]);
    bench.end(n);
    sum = 1;
  } else {
    for (let i = 0; i < size * 4; i++) {
      counter.add(keys[(i * i + 7 * i) % size]);
    }
    const rounds = Math.max(1, Math.floor(n / size));
    bench.start();
    for (let r = 0; r < rounds; r++) sum += counter.mostCommon(top).length;
    bench.end(rounds);
  }
  assert.ok(sum > 0);
}
