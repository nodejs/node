'use strict';

// Compares BitSet with a Set of numbers and with a Uint8Array used as an
// array of booleans (with a separately maintained count), for a set of
// integers from 0 to range - 1 that holds about half of them.
// add adds and deletes pseudo-random members, has looks them up, iterate
// visits all members with for...of (forEach() for the Uint8Array; a Set
// does not visit them in order), and
// union combines two sets into a new one.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['Set', 'Uint8Array', 'BitSet'],
  op: ['add', 'has', 'iterate', 'union'],
  range: [1024, 1048576],
  n: [1e6],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

// Minimal adapters with the BitSet method names.
class BooleanArray {
  constructor(range) {
    this.array = new Uint8Array(range);
    this.size = 0;
  }
  add(i) {
    if (this.array[i] === 0) {
      this.array[i] = 1;
      this.size++;
    }
    return this;
  }
  delete(i) {
    if (this.array[i] === 0) return false;
    this.array[i] = 0;
    this.size--;
    return true;
  }
  has(i) {
    return this.array[i] === 1;
  }
  union(other) {
    const result = new BooleanArray(this.array.length);
    const a = this.array;
    const b = other.array;
    const c = result.array;
    let size = 0;
    for (let i = 0; i < a.length; i++) size += (c[i] = a[i] | b[i]);
    result.size = size;
    return result;
  }
  forEach(callback) {
    const a = this.array;
    for (let i = 0; i < a.length; i++) if (a[i] === 1) callback(i);
  }
}

function create(impl, range) {
  const { BitSet } = require('node:collections/bitset');
  switch (impl) {
    case 'Set': return new Set();
    case 'Uint8Array': return new BooleanArray(range);
    default: return new BitSet(range);
  }
}

function fill(impl, range, seed) {
  const set = create(impl, range);
  const mask = range - 1;
  for (let i = 0; i < range / 2; i++) set.add((i * seed) & mask);
  return set;
}

function main({ impl, op, range, n }) {
  const mask = range - 1;
  const set = fill(impl, range, 7919);
  let count = 0;
  if (op === 'add') {
    bench.start();
    for (let i = 0; i < n; i++) {
      const index = (i * 2654435761) & mask;
      if (i & 1) set.delete(index); else set.add(index);
    }
    bench.end(n);
    count = set.size;
  } else if (op === 'has') {
    bench.start();
    for (let i = 0; i < n; i++) {
      if (set.has((i * 2654435761) & mask)) count++;
    }
    bench.end(n);
  } else if (op === 'iterate') {
    const rounds = Math.max(1, Math.round(n / range));
    bench.start();
    for (let r = 0; r < rounds; r++) {
      if (impl === 'Uint8Array') {
        set.forEach((value) => { count += value & 1; });
      } else {
        for (const value of set) count += value & 1;
      }
    }
    bench.end(rounds * range);
  } else {
    const other = fill(impl, range, 104729);
    const rounds = Math.max(1, Math.round(n / range));
    bench.start();
    for (let r = 0; r < rounds; r++) {
      count += set.union(other).size;
    }
    bench.end(rounds * range);
  }
  assert.ok(count >= 0);
}
