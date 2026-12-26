'use strict';

// Compares SortedMap with the ways people keep sorted data today:
// SortedArray is a pair of sorted arrays searched with a binary search and
// updated with splice(), and Map is a Map whose keys are sorted whenever they
// are needed in order.
//
// insert-random and insert-sequential add `size` keys to an empty
// structure, get looks up existing keys, delete removes every key in random
// order, iterate visits every entry in key order, and range visits the 100
// entries after a random key.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['SortedMap', 'SortedArray', 'Map'],
  op: ['insert-random', 'insert-sequential', 'get', 'delete', 'iterate',
       'range'],
  size: [1e3, 1e5],
  n: [2e5],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

class SortedArray {
  keys = [];
  values = [];

  #search(key) {
    const keys = this.keys;
    let lo = 0;
    let hi = keys.length;
    while (lo < hi) {
      const mid = (lo + hi) >>> 1;
      if (keys[mid] < key) lo = mid + 1;
      else hi = mid;
    }
    return lo;
  }

  get(key) {
    const i = this.#search(key);
    if (this.keys[i] === key) return this.values[i];
  }

  set(key, value) {
    const i = this.#search(key);
    if (this.keys[i] === key) {
      this.values[i] = value;
    } else {
      this.keys.splice(i, 0, key);
      this.values.splice(i, 0, value);
    }
    return this;
  }

  delete(key) {
    const i = this.#search(key);
    if (this.keys[i] !== key) return false;
    this.keys.splice(i, 1);
    this.values.splice(i, 1);
    return true;
  }

  range(low, count) {
    let sum = 0;
    const end = Math.min(this.keys.length, this.#search(low) + count);
    for (let i = this.#search(low); i < end; i++) sum += this.values[i];
    return sum;
  }

  iterate() {
    let sum = 0;
    for (let i = 0; i < this.keys.length; i++) sum += this.values[i];
    return sum;
  }
}

function create(impl) {
  const { SortedMap } = require('node:collections/sortedmap');
  switch (impl) {
    case 'SortedMap': return new SortedMap();
    case 'SortedArray': return new SortedArray();
    default: return new Map();
  }
}

// A permutation of 0..size-1.
function shuffled(size) {
  const keys = [];
  for (let i = 0; i < size; i++) keys.push(i);
  let seed = 42;
  for (let i = size - 1; i > 0; i--) {
    seed = (seed * 1103515245 + 12345) & 0x7fffffff;
    const j = seed % (i + 1);
    [keys[i], keys[j]] = [keys[j], keys[i]];
  }
  return keys;
}

function iterate(impl, map) {
  let sum = 0;
  if (impl === 'SortedMap') {
    for (const { 1: value } of map) sum += value;
  } else if (impl === 'SortedArray') {
    sum = map.iterate();
  } else {
    const keys = [...map.keys()].sort((a, b) => a - b);
    for (let i = 0; i < keys.length; i++) sum += map.get(keys[i]);
  }
  return sum;
}

function range(impl, map, low, count) {
  let sum = 0;
  if (impl === 'SortedMap') {
    for (const value of map.valuesBetween(low, undefined)) {
      sum += value;
      if (--count === 0) break;
    }
  } else if (impl === 'SortedArray') {
    sum = map.range(low, count);
  } else {
    const keys = [...map.keys()].filter((k) => k >= low).sort((a, b) => a - b);
    for (let i = 0; i < count && i < keys.length; i++) sum += map.get(keys[i]);
  }
  return sum;
}

function main({ impl, op, size, n }) {
  const random = shuffled(size);
  let sum = 0;
  if (op === 'insert-random' || op === 'insert-sequential') {
    const keys = op === 'insert-random' ?
      random : random.slice().sort((a, b) => a - b);
    const rounds = Math.max(1, Math.round(n / size));
    bench.start();
    for (let r = 0; r < rounds; r++) {
      const map = create(impl);
      for (let i = 0; i < size; i++) map.set(keys[i], i);
      sum += map.size ?? map.keys.length;
    }
    bench.end(rounds * size);
    assert.strictEqual(sum, rounds * size);
    return;
  }

  const map = create(impl);
  for (let i = 0; i < size; i++) map.set(random[i], i);
  if (op === 'get') {
    bench.start();
    for (let i = 0; i < n; i++) sum += map.get(random[i % size]);
    bench.end(n);
    assert.ok(sum >= 0);
  } else if (op === 'delete') {
    const rounds = Math.max(1, Math.round(n / size));
    const maps = [];
    for (let r = 0; r < rounds; r++) {
      const copy = create(impl);
      for (let i = 0; i < size; i++) copy.set(random[i], i);
      maps.push(copy);
    }
    const order = random.slice().reverse();
    bench.start();
    for (let r = 0; r < rounds; r++) {
      const copy = maps[r];
      for (let i = 0; i < size; i++) sum += copy.delete(order[i]) ? 1 : 0;
    }
    bench.end(rounds * size);
    assert.strictEqual(sum, rounds * size);
  } else if (op === 'iterate') {
    const rounds = Math.max(1, Math.round(n / size));
    bench.start();
    for (let r = 0; r < rounds; r++) sum += iterate(impl, map);
    bench.end(rounds * size);
    assert.ok(sum > 0 || size === 1);
  } else {
    // Map sorts all of its keys for each query.
    const rounds = impl === 'Map' ? Math.max(1, Math.round(n * 10 / size)) : n;
    bench.start();
    for (let r = 0; r < rounds; r++) {
      sum += range(impl, map, random[r % size], 100);
    }
    bench.end(rounds);
    assert.ok(sum >= 0);
  }
}
