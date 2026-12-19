'use strict';

// Compares FenwickTree with the two ways prefix sums are usually kept: a
// plain array that is summed for each query (naive), and an array of prefix
// sums that is recomputed from the updated index on (prefix-array). mixed
// updates a value and computes a prefix sum per operation. sample updates a
// weight and picks an index at random in proportion to the weights.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['naive', 'prefix-array', 'FenwickTree'],
  op: ['mixed', 'sample'],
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

function naive(size, op, n, random) {
  const values = new Float64Array(size).fill(1);
  let total = size;
  let result = 0;
  bench.start();
  for (let i = 0; i < n; i++) {
    const index = random(size);
    const delta = random(3);
    values[index] += delta;
    total += delta;
    if (op === 'mixed') {
      const end = random(size + 1);
      let sum = 0;
      for (let j = 0; j < end; j++) sum += values[j];
      result += sum;
    } else {
      const target = random(total);
      let sum = 0;
      let j = 0;
      while (j < size - 1 && (sum += values[j]) <= target) j++;
      result += j;
    }
  }
  bench.end(n);
  return result;
}

function prefixArray(size, op, n, random) {
  const values = new Float64Array(size).fill(1);
  // prefix[i] is the sum of values[0, i).
  const prefix = new Float64Array(size + 1);
  for (let i = 0; i < size; i++) prefix[i + 1] = prefix[i] + values[i];
  let result = 0;
  bench.start();
  for (let i = 0; i < n; i++) {
    const index = random(size);
    values[index] += random(3);
    for (let j = index; j < size; j++) prefix[j + 1] = prefix[j] + values[j];
    if (op === 'mixed') {
      result += prefix[random(size + 1)];
    } else {
      const target = random(prefix[size]);
      // The first index whose prefix sum is greater than target.
      let lo = 0;
      let hi = size - 1;
      while (lo < hi) {
        const mid = (lo + hi) >>> 1;
        if (prefix[mid + 1] > target) hi = mid;
        else lo = mid + 1;
      }
      result += lo;
    }
  }
  bench.end(n);
  return result;
}

function fenwick(size, op, n, random) {
  const { FenwickTree } = require('node:collections/range');
  const tree = FenwickTree.from(new Float64Array(size).fill(1));
  let total = size;
  let result = 0;
  bench.start();
  for (let i = 0; i < n; i++) {
    const delta = random(3);
    tree.add(random(size), delta);
    total += delta;
    if (op === 'mixed') {
      result += tree.prefixSum(random(size + 1));
    } else {
      result += tree.upperBound(random(total));
    }
  }
  bench.end(n);
  return result;
}

function main({ impl, op, size, n }) {
  const random = makeRandom();
  let result;
  switch (impl) {
    case 'naive': result = naive(size, op, n, random); break;
    case 'prefix-array': result = prefixArray(size, op, n, random); break;
    default: result = fenwick(size, op, n, random);
  }
  assert.ok(result >= 0);
}
