'use strict';

// Compares MultiMap with the Map<K, V[]> that applications write today.
// add adds n pairs spread over `keys` keys. get reads the values of a key
// (MultiMap returns a copy; the Map baseline returns its own array, which
// callers then must not modify). remove deletes a value from a key and adds
// it back. iterate visits every [key, value] pair.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['Map', 'MultiMap'],
  op: ['add', 'get', 'remove', 'iterate'],
  keys: [16, 4096],
  perKey: [4],
  n: [1e6],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

class ArrayMap {
  constructor() {
    this.map = new Map();
  }

  add(key, value) {
    const values = this.map.get(key);
    if (values === undefined) this.map.set(key, [value]);
    else values.push(value);
    return this;
  }

  get(key) {
    return this.map.get(key) ?? [];
  }

  delete(key, value) {
    const values = this.map.get(key);
    if (values === undefined) return false;
    const index = values.indexOf(value);
    if (index === -1) return false;
    values.splice(index, 1);
    if (values.length === 0) this.map.delete(key);
    return true;
  }

  clear() {
    this.map.clear();
  }

  *[Symbol.iterator]() {
    for (const { 0: key, 1: values } of this.map) {
      for (const value of values) yield [key, value];
    }
  }
}

function main({ impl, op, keys, perKey, n }) {
  const { MultiMap } = require('node:collections/multimap');
  const multiMap = impl === 'Map' ? new ArrayMap() : new MultiMap();
  const names = [];
  for (let i = 0; i < keys; i++) names.push(`key${i}`);
  const fill = () => {
    for (let i = 0; i < keys * perKey; i++) {
      multiMap.add(names[i % keys], i);
    }
  };
  let sum = 0;
  switch (op) {
    case 'add': {
      const total = keys * perKey;
      const rounds = Math.max(1, Math.floor(n / total));
      bench.start();
      for (let r = 0; r < rounds; r++) {
        multiMap.clear();
        fill();
      }
      bench.end(rounds * total);
      break;
    }
    case 'get':
      fill();
      bench.start();
      for (let i = 0; i < n; i++) sum += multiMap.get(names[i % keys]).length;
      bench.end(n);
      break;
    case 'remove':
      fill();
      bench.start();
      for (let i = 0; i < n; i++) {
        // The value added first for a key is its index.
        const index = i % keys;
        multiMap.delete(names[index], index);
        multiMap.add(names[index], index);
      }
      bench.end(n);
      break;
    default: {
      fill();
      const total = keys * perKey;
      const rounds = Math.max(1, Math.floor(n / total));
      bench.start();
      for (let r = 0; r < rounds; r++) {
        for (const { 1: value } of multiMap) sum += value;
      }
      bench.end(rounds * total);
    }
  }
  assert.ok(sum >= 0);
}
