'use strict';

// Compares DisjointSet and KeyedDisjointSet with the union-find that
// applications often write: NaiveMap is a Map from element to parent that
// links one root under the other without union by size or path compression,
// and CompressedArray is an Array of parents with recursive path compression
// but no union by size. Each operation
// is a union() of two random elements, or with op=mixed, every other
// operation is a connected() query instead.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['NaiveMap', 'CompressedArray', 'DisjointSet', 'KeyedDisjointSet'],
  op: ['union', 'mixed'],
  size: [1024, 65536],
  n: [2e5],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

class NaiveMap {
  parent = new Map();
  constructor(size) {
    for (let i = 0; i < size; i++) this.parent.set(i, i);
  }
  find(x) {
    while (this.parent.get(x) !== x) x = this.parent.get(x);
    return x;
  }
  union(a, b) {
    const rootA = this.find(a);
    const rootB = this.find(b);
    if (rootA === rootB) return false;
    this.parent.set(rootA, rootB);
    return true;
  }
  connected(a, b) {
    return this.find(a) === this.find(b);
  }
}

class CompressedArray {
  constructor(size) {
    this.parent = Array.from({ length: size }, (_, i) => i);
  }
  find(x) {
    const parent = this.parent[x];
    if (parent === x) return x;
    return this.parent[x] = this.find(parent);
  }
  union(a, b) {
    const rootA = this.find(a);
    const rootB = this.find(b);
    if (rootA === rootB) return false;
    this.parent[rootA] = rootB;
    return true;
  }
  connected(a, b) {
    return this.find(a) === this.find(b);
  }
}

function create(impl, size) {
  const { DisjointSet, KeyedDisjointSet } =
    require('node:collections/disjointset');
  switch (impl) {
    case 'NaiveMap': return new NaiveMap(size);
    case 'CompressedArray': return new CompressedArray(size);
    case 'DisjointSet': return new DisjointSet(size);
    default: {
      const set = new KeyedDisjointSet();
      for (let i = 0; i < size; i++) set.add(i);
      return set;
    }
  }
}

function main({ impl, op, size, n }) {
  const set = create(impl, size);
  const pairs = new Int32Array(8192);
  let seed = 42;
  for (let i = 0; i < pairs.length; i++) {
    seed = (seed * 1103515245 + 12345) >>> 0;
    pairs[i] = seed % size;
  }
  const mask = pairs.length - 1;
  let merged = 0;
  if (op === 'union') {
    bench.start();
    for (let i = 0; i < n; i++) {
      if (set.union(pairs[(2 * i) & mask], pairs[(2 * i + 1) & mask])) {
        merged++;
      }
    }
    bench.end(n);
  } else {
    bench.start();
    for (let i = 0; i < n; i++) {
      const a = pairs[(2 * i) & mask];
      const b = pairs[(2 * i + 1) & mask];
      if (i & 1 ? set.connected(a, b) : set.union(a, b)) merged++;
    }
    bench.end(n);
  }
  assert.ok(merged >= 0);
}
