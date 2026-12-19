'use strict';

// Compares SetMultiMap with the Map<K, Set<V>> that applications write today.
// add adds n pairs spread over `keys` keys. has looks up a value of a key.
// remove deletes a value from a key and adds it back. valuesOf visits the
// values of a key, and iterate visits every [key, value] pair. Rates are per
// value.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['Map', 'SetMultiMap'],
  op: ['add', 'has', 'remove', 'valuesOf', 'iterate'],
  keys: [16, 4096],
  perKey: [4],
  n: [1e6],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

class SetMap {
  constructor() {
    this.map = new Map();
  }

  add(key, value) {
    const values = this.map.get(key);
    if (values === undefined) this.map.set(key, new Set([value]));
    else values.add(value);
    return this;
  }

  has(key, value) {
    return this.map.get(key)?.has(value) ?? false;
  }

  delete(key, value) {
    const values = this.map.get(key);
    if (values === undefined || !values.delete(value)) return false;
    if (values.size === 0) this.map.delete(key);
    return true;
  }

  clear() {
    this.map.clear();
  }

  valuesOf(key) {
    return this.map.get(key) ?? [];
  }

  *[Symbol.iterator]() {
    for (const { 0: key, 1: values } of this.map) {
      for (const value of values) yield [key, value];
    }
  }
}

function main({ impl, op, keys, perKey, n }) {
  const { SetMultiMap } = require('node:collections/multimap');
  const setMultiMap = impl === 'Map' ? new SetMap() : new SetMultiMap();
  const names = [];
  for (let i = 0; i < keys; i++) names.push(`key${i}`);
  const total = keys * perKey;
  const fill = () => {
    for (let i = 0; i < total; i++) setMultiMap.add(names[i % keys], i);
  };
  const rounds = Math.max(1, Math.floor(n / total));
  let sum = 0;
  switch (op) {
    case 'add':
      bench.start();
      for (let r = 0; r < rounds; r++) {
        setMultiMap.clear();
        fill();
      }
      bench.end(rounds * total);
      break;
    case 'has':
      fill();
      bench.start();
      for (let i = 0; i < n; i++) {
        const value = i % total;
        if (setMultiMap.has(names[value % keys], value)) sum++;
      }
      bench.end(n);
      assert.strictEqual(sum, n);
      break;
    case 'remove':
      fill();
      bench.start();
      for (let i = 0; i < n; i++) {
        const value = i % total;
        const name = names[value % keys];
        setMultiMap.delete(name, value);
        setMultiMap.add(name, value);
      }
      bench.end(n);
      break;
    case 'valuesOf':
      fill();
      bench.start();
      for (let r = 0; r < rounds; r++) {
        for (let k = 0; k < keys; k++) {
          for (const value of setMultiMap.valuesOf(names[k])) sum += value;
        }
      }
      bench.end(rounds * total);
      break;
    default:
      fill();
      bench.start();
      for (let r = 0; r < rounds; r++) {
        for (const { 1: value } of setMultiMap) sum += value;
      }
      bench.end(rounds * total);
  }
  assert.ok(sum >= 0);
}
