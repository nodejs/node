'use strict';

// Compares lookups and iteration in a PersistentMap and a PersistentSet with
// a Map, a Set and a plain object, each holding `size` keys. Map and Set
// cache the hash of a string key in the string; PersistentMap computes it on
// each lookup.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['PersistentMap', 'Map', 'object', 'PersistentSet', 'Set'],
  op: ['get', 'iterate'],
  keys: ['string', 'number'],
  size: [16, 1024, 65536],
  n: [1e6],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

function create(impl, keys) {
  const { PersistentMap, PersistentSet } =
    require('node:collections/persistent');
  const entries = keys.map((key, i) => [key, i]);
  switch (impl) {
    case 'PersistentMap': return PersistentMap.from(entries);
    case 'Map': return new Map(entries);
    case 'object': return Object.fromEntries(entries);
    case 'PersistentSet': return PersistentSet.from(keys);
    default: return new Set(keys);
  }
}

function main({ impl, op, keys: keyType, size, n }) {
  const keys = [];
  for (let i = 0; i < size; i++) {
    keys.push(keyType === 'string' ? `key${i}` : i * 3);
  }
  const map = create(impl, keys);
  const mask = size - 1;
  let sum = 0;
  if (op === 'get') {
    bench.start();
    if (impl === 'object') {
      for (let i = 0; i < n; i++) sum += map[keys[(i * 7919) & mask]];
    } else if (impl === 'PersistentSet' || impl === 'Set') {
      for (let i = 0; i < n; i++) sum += map.has(keys[(i * 7919) & mask]);
    } else {
      for (let i = 0; i < n; i++) sum += map.get(keys[(i * 7919) & mask]);
    }
    bench.end(n);
  } else {
    const reps = Math.max(1, Math.round(n / size));
    const iterable = impl === 'object' ? Object.values(map) : map;
    bench.start();
    for (let i = 0; i < reps; i++) {
      for (const value of iterable) sum += typeof value === 'number' ? 1 : 0;
    }
    bench.end(reps * size);
  }
  assert.ok(sum >= 0);
}
