'use strict';

// Compares RingBuffer, Float64RingBuffer and SlidingWindow with a plain Array
// used the same way. queue keeps `size` items and does a push() and a shift()
// per operation, which is O(n) for an Array. window pushes into a buffer
// bounded at `size` items, which for an Array means a shift() once it is
// full. random reads items with at(). SlidingWindow has no shift(), so it
// only runs window and random.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['Array', 'RingBuffer', 'Float64RingBuffer', 'SlidingWindow'],
  op: ['queue', 'window', 'random'],
  size: [16, 1024, 65536],
  n: [1e6],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
  combinationFilter: ({ impl, op }) => impl !== 'SlidingWindow' || op !== 'queue',
});

function create(impl, capacity, size) {
  const { RingBuffer, Float64RingBuffer, SlidingWindow } =
    require('node:collections/ringbuffer');
  switch (impl) {
    case 'Array': return [];
    case 'RingBuffer': return new RingBuffer({ capacity });
    // The random op reads a full window of `size` items.
    case 'SlidingWindow': return new SlidingWindow({ capacity: capacity ?? size });
    default: return new Float64RingBuffer({ capacity });
  }
}

function main({ impl, op, size, n }) {
  const capacity = op === 'window' ? size : undefined;
  const ring = create(impl, capacity, size);
  for (let i = 0; i < size; i++) ring.push(i);
  let sum = 0;
  if (op === 'queue') {
    bench.start();
    for (let i = 0; i < n; i++) {
      ring.push(i);
      sum += ring.shift();
    }
    bench.end(n);
  } else if (op === 'window') {
    const isArray = impl === 'Array';
    bench.start();
    for (let i = 0; i < n; i++) {
      if (isArray && ring.length === size) ring.shift();
      ring.push(i);
    }
    bench.end(n);
    sum = ring.at(-1);
  } else {
    const mask = size - 1;
    bench.start();
    for (let i = 0; i < n; i++) {
      sum += ring.at((i * 7919) & mask);
    }
    bench.end(n);
  }
  assert.ok(sum >= 0);
}
