'use strict';

// Compares IntervalTree with filtering an array of { low, high, value }
// objects. The intervals are short and spread out, so that each query has
// only a few results. overlapping and containing run queries against `size`
// intervals. add-delete adds an interval and removes another one.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['Array', 'IntervalTree'],
  op: ['overlapping', 'containing', 'add-delete'],
  size: [1024, 65536],
  n: [1e4],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

// A deterministic xorshift generator that returns integers in [0, n).
function makeRandom() {
  let seed = 2463534242;
  return (n) => {
    seed ^= seed << 13;
    seed ^= seed >>> 17;
    seed ^= seed << 5;
    return (seed >>> 0) % n;
  };
}

function main({ impl, op, size, n }) {
  const random = makeRandom();
  const span = size * 10;
  const intervals = [];
  for (let i = 0; i < size; i++) {
    const low = random(span);
    intervals.push([low, low + random(20), i]);
  }
  let result = 0;
  if (impl === 'Array') {
    const array = intervals.map(([low, high, value]) => ({ low, high, value }));
    bench.start();
    for (let i = 0; i < n; i++) {
      if (op === 'add-delete') {
        const low = random(span);
        array.push({ low, high: low + random(20), value: size + i });
        const { value } = array[random(array.length)];
        const index = array.findIndex((e) => e.value === value);
        array.splice(index, 1);
        result++;
      } else {
        const low = random(span);
        const high = op === 'overlapping' ? low + 20 : low;
        for (let j = 0; j < array.length; j++) {
          const e = array[j];
          if (e.low <= high && low <= e.high) result++;
        }
      }
    }
    bench.end(n);
  } else {
    const { IntervalTree } = require('node:collections/range');
    const tree = IntervalTree.from(intervals);
    // The intervals that add-delete can delete, kept in an array so that a
    // random one can be picked.
    const live = intervals.slice();
    bench.start();
    for (let i = 0; i < n; i++) {
      if (op === 'add-delete') {
        const low = random(span);
        const entry = [low, low + random(20), size + i];
        tree.add(entry[0], entry[1], entry[2]);
        live.push(entry);
        const index = random(live.length);
        const [l, h, v] = live[index];
        live[index] = live[live.length - 1];
        live.pop();
        if (tree.delete(l, h, v)) result++;
      } else {
        const low = random(span);
        const iterator = op === 'overlapping' ?
          tree.overlapping(low, low + 20) : tree.containing(low);
        for (const entry of iterator) if (entry !== undefined) result++;
      }
    }
    bench.end(n);
  }
  assert.ok(result >= 0);
}
