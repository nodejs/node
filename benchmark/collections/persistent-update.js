'use strict';

// Compares PersistentMap with the ways an immutable map is usually updated
// today: copying a Map on each update (`new Map(old).set(k, v)`) and
// spreading an object (`{ ...old, [k]: v }`). Each map starts with `size`
// string keys.
//
// set replaces the value of an existing key, keeping the latest version.
// delete removes a key from the starting map (the result is discarded).
// build creates a map with `size` keys from scratch, one update at a time for
// the baselines and with PersistentMap.from() (a builder) for PersistentMap.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['PersistentMap', 'Map-copy', 'object-spread'],
  op: ['set', 'delete', 'build'],
  size: [16, 256, 2048],
  n: [1e4],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

const impls = {
  'PersistentMap': {
    create(keys) {
      const { PersistentMap } = require('node:collections/persistent');
      return PersistentMap.from(keys.map((key, i) => [key, i]));
    },
    set: (map, key, value) => map.set(key, value),
    delete: (map, key) => map.delete(key),
    build(keys) {
      const { PersistentMap } = require('node:collections/persistent');
      return PersistentMap.from(keys.map((key, i) => [key, i]));
    },
  },
  'Map-copy': {
    create: (keys) => new Map(keys.map((key, i) => [key, i])),
    set: (map, key, value) => new Map(map).set(key, value),
    delete(map, key) {
      const copy = new Map(map);
      copy.delete(key);
      return copy;
    },
    build(keys) {
      let map = new Map();
      for (let i = 0; i < keys.length; i++) map = new Map(map).set(keys[i], i);
      return map;
    },
  },
  'object-spread': {
    create: (keys) => Object.fromEntries(keys.map((key, i) => [key, i])),
    set: (object, key, value) => ({ ...object, [key]: value }),
    delete(object, key) {
      const { [key]: _, ...rest } = object;
      return rest;
    },
    build(keys) {
      let object = {};
      for (let i = 0; i < keys.length; i++) object = { ...object, [keys[i]]: i };
      return object;
    },
  },
};

function main({ impl, op, size, n }) {
  const { create, set, delete: remove, build } = impls[impl];
  const keys = [];
  for (let i = 0; i < size; i++) keys.push(`key${i}`);
  let map = create(keys);
  let sink;
  const mask = size - 1;
  switch (op) {
    case 'set':
      bench.start();
      for (let i = 0; i < n; i++) map = set(map, keys[(i * 7919) & mask], i);
      bench.end(n);
      sink = map;
      break;
    case 'delete':
      bench.start();
      for (let i = 0; i < n; i++) sink = remove(map, keys[(i * 7919) & mask]);
      bench.end(n);
      break;
    default: {
      // Build until at least n keys have been inserted.
      const reps = Math.max(1, Math.round(n / size));
      bench.start();
      for (let i = 0; i < reps; i++) sink = build(keys);
      bench.end(reps * size);
    }
  }
  assert.ok(sink !== undefined);
}
