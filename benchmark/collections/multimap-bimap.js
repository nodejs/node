'use strict';

// Compares BiMap with the pair of Maps that applications keep in sync
// today. set pairs an existing key with a value that is in use by another
// key, which removes that key's pairing. get and getKey look up by
// key and by value.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['TwoMaps', 'BiMap'],
  op: ['set', 'get', 'getKey'],
  size: [16, 4096],
  n: [1e6],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

class TwoMaps {
  constructor() {
    this.forward = new Map();
    this.reverse = new Map();
  }

  set(key, value) {
    if (this.forward.has(key)) this.reverse.delete(this.forward.get(key));
    if (this.reverse.has(value)) this.forward.delete(this.reverse.get(value));
    this.forward.set(key, value);
    this.reverse.set(value, key);
    return this;
  }

  get(key) {
    return this.forward.get(key);
  }

  getKey(value) {
    return this.reverse.get(value);
  }
}

function main({ impl, op, size, n }) {
  const { BiMap } = require('node:collections/multimap');
  const biMap = impl === 'TwoMaps' ? new TwoMaps() : new BiMap();
  const keys = [];
  const values = [];
  for (let i = 0; i < size; i++) {
    keys.push(`key${i}`);
    values.push(`value${i}`);
    biMap.set(keys[i], values[i]);
  }
  let sum = 0;
  switch (op) {
    case 'set':
      bench.start();
      // Each round pairs every key with the value of the key r places on,
      // so that each set() replaces two pairings.
      for (let i = 0; i < n; i++) {
        biMap.set(keys[i % size], values[(i + Math.floor(i / size)) % size]);
      }
      bench.end(n);
      sum = 1;
      break;
    case 'get':
      bench.start();
      for (let i = 0; i < n; i++) {
        if (biMap.get(keys[i % size]) !== undefined) sum++;
      }
      bench.end(n);
      break;
    default:
      bench.start();
      for (let i = 0; i < n; i++) {
        if (biMap.getKey(values[i % size]) !== undefined) sum++;
      }
      bench.end(n);
  }
  assert.ok(sum > 0);
}
