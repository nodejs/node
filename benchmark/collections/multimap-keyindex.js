'use strict';

// Compares KeyIndex with the Map from key to integer and array of keys that
// applications write today. add looks up or adds n keys drawn from `size`
// distinct keys, starting empty. indexOf and keyOf look up keys and integers
// that are present.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['Map', 'KeyIndex'],
  op: ['add', 'indexOf', 'keyOf'],
  size: [16, 65536],
  n: [1e6],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

class MapIndex {
  constructor() {
    this.map = new Map();
    this.keys = [];
  }

  add(key) {
    let index = this.map.get(key);
    if (index === undefined) {
      index = this.keys.length;
      this.map.set(key, index);
      this.keys.push(key);
    }
    return index;
  }

  indexOf(key) {
    return this.map.get(key) ?? -1;
  }

  keyOf(index) {
    return this.keys[index];
  }
}

function main({ impl, op, size, n }) {
  const { KeyIndex } = require('node:collections/multimap');
  const ids = impl === 'Map' ? new MapIndex() : new KeyIndex();
  const keys = [];
  for (let i = 0; i < size; i++) keys.push(`key${i}`);
  let sum = 0;
  if (op === 'add') {
    bench.start();
    for (let i = 0; i < n; i++) sum += ids.add(keys[(i * 7919) % size]);
    bench.end(n);
  } else {
    for (let i = 0; i < size; i++) ids.add(keys[i]);
    bench.start();
    if (op === 'indexOf') {
      for (let i = 0; i < n; i++) sum += ids.indexOf(keys[(i * 7919) % size]);
    } else {
      for (let i = 0; i < n; i++) sum += ids.keyOf((i * 7919) % size).length;
    }
    bench.end(n);
  }
  assert.ok(sum >= 0);
}
