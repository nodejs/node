'use strict';

// Compares the sketches with the exact structures people use today.
// distinct: HyperLogLog.add() and a final count() against Set.add() and
// set.size, over `keys` distinct keys. distinct-progressive: the same with
// ProgressiveSketch. frequency-add and frequency-estimate:
// CountMinSketch.add() and estimate() against a Map of counters, for a
// stream over `keys` distinct keys.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['exact', 'sketch'],
  op: ['distinct', 'distinct-progressive', 'frequency-add', 'frequency-estimate'],
  keys: [1000, 1000000],
  n: [1e6],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

function main({ impl, op, keys, n }) {
  const {
    CountMinSketch,
    HyperLogLog,
    ProgressiveSketch,
  } = require('node:collections/sketch');
  const strings = [];
  for (let i = 0; i < Math.min(keys, n); i++) strings.push(`item:${i}`);
  const length = strings.length;
  let result = 0;
  if (op === 'distinct' || op === 'distinct-progressive') {
    bench.start();
    if (impl === 'exact') {
      const set = new Set();
      for (let i = 0; i < n; i++) set.add(strings[i % length]);
      result = set.size;
    } else {
      const sketch = op === 'distinct' ?
        new HyperLogLog() : new ProgressiveSketch();
      for (let i = 0; i < n; i++) sketch.add(strings[i % length]);
      result = sketch.count();
    }
    bench.end(n);
  } else {
    let counter;
    if (impl === 'exact') {
      counter = new Map();
    } else {
      counter = new CountMinSketch({ epsilon: 0.0001, delta: 0.01 });
    }
    const add = impl === 'exact' ?
      (key) => counter.set(key, (counter.get(key) ?? 0) + 1) :
      (key) => counter.add(key);
    const estimate = impl === 'exact' ?
      (key) => counter.get(key) ?? 0 :
      (key) => counter.estimate(key);
    if (op === 'frequency-add') {
      bench.start();
      for (let i = 0; i < n; i++) add(strings[(i * 7919) % length]);
      bench.end(n);
    } else {
      for (let i = 0; i < n; i++) add(strings[(i * 7919) % length]);
      bench.start();
      for (let i = 0; i < n; i++) result += estimate(strings[i % length]);
      bench.end(n);
    }
  }
  assert.ok(result >= 0);
}
