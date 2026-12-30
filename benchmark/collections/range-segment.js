'use strict';

// Compares SegmentTree and Float64SegmentTree with scanning a plain array for
// each query (naive). Each operation replaces a value and then computes the
// sum, minimum or maximum of a random range.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['naive', 'SegmentTree', 'Float64SegmentTree'],
  operation: ['sum', 'min', 'max'],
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

function naive(operation, size, n, random) {
  const values = new Float64Array(size);
  for (let i = 0; i < size; i++) values[i] = random(1000);
  let result = 0;
  bench.start();
  for (let i = 0; i < n; i++) {
    values[random(size)] = random(1000);
    const a = random(size + 1);
    const b = random(size + 1);
    const start = a < b ? a : b;
    const end = a < b ? b : a;
    let acc = operation === 'sum' ? 0 :
      operation === 'min' ? Infinity : -Infinity;
    if (operation === 'sum') {
      for (let j = start; j < end; j++) acc += values[j];
    } else if (operation === 'min') {
      for (let j = start; j < end; j++) if (values[j] < acc) acc = values[j];
    } else {
      for (let j = start; j < end; j++) if (values[j] > acc) acc = values[j];
    }
    if (start < end) result += acc;
  }
  bench.end(n);
  return result;
}

function segment(impl, operation, size, n, random) {
  const { SegmentTree, Float64SegmentTree } =
    require('node:collections/range');
  const values = [];
  for (let i = 0; i < size; i++) values.push(random(1000));
  let tree;
  if (impl === 'SegmentTree') {
    const options = {
      sum: { combine: (a, b) => a + b, identity: 0 },
      min: { combine: (a, b) => (a < b ? a : b), identity: Infinity },
      max: { combine: (a, b) => (a > b ? a : b), identity: -Infinity },
    }[operation];
    tree = SegmentTree.from(values, options);
  } else {
    tree = Float64SegmentTree.from(values, { operation });
  }
  let result = 0;
  bench.start();
  for (let i = 0; i < n; i++) {
    tree.set(random(size), random(1000));
    const a = random(size + 1);
    const b = random(size + 1);
    if (a !== b) result += a < b ? tree.query(a, b) : tree.query(b, a);
  }
  bench.end(n);
  return result;
}

function main({ impl, operation, size, n }) {
  const random = makeRandom();
  const result = impl === 'naive' ?
    naive(operation, size, n, random) :
    segment(impl, operation, size, n, random);
  assert.ok(result >= 0);
}
