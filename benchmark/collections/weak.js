'use strict';

// Compares WeakValueMap and IterableWeakSet with the Map and Set that keep their
// values alive, and with a Map or Set of WeakRefs whose entries are never
// removed. The values stay alive, so this does not measure the garbage collector
// reclaiming them. set adds n entries. replace gives n keys another value, or
// removes and adds n values of a set. get looks up n keys or values. iterate
// goes through n entries.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  type: ['map', 'set'],
  impl: ['strong', 'WeakRef', 'weak'],
  op: ['set', 'replace', 'get', 'iterate'],
  n: [1e5],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

class WeakRefMap {
  map = new Map();

  set(key, value) {
    this.map.set(key, new WeakRef(value));
  }

  get(key) {
    return this.map.get(key)?.deref();
  }

  *values() {
    for (const ref of this.map.values()) {
      const value = ref.deref();
      if (value !== undefined) yield value;
    }
  }
}

class WeakRefSet {
  refs = new Set();
  refOf = new WeakMap();

  add(value) {
    if (this.refOf.has(value)) return;
    const ref = new WeakRef(value);
    this.refs.add(ref);
    this.refOf.set(value, ref);
  }

  has(value) {
    return this.refOf.has(value);
  }

  delete(value) {
    this.refs.delete(this.refOf.get(value));
    return this.refOf.delete(value);
  }

  *values() {
    for (const ref of this.refs) {
      const value = ref.deref();
      if (value !== undefined) yield value;
    }
  }
}

function benchMap(map, op, keys, values, n) {
  let sum = 0;
  if (op !== 'set') {
    for (let i = 0; i < n; i++) map.set(keys[i], values[i]);
  }
  bench.start();
  if (op === 'set') {
    for (let i = 0; i < n; i++) map.set(keys[i], values[i]);
  } else if (op === 'replace') {
    for (let i = 0; i < n; i++) map.set(keys[i], values[n - 1 - i]);
  } else if (op === 'get') {
    for (let i = 0; i < n; i++) sum += map.get(keys[i]).i;
  } else {
    for (const value of map.values()) sum += value.i;
  }
  bench.end(n);
  return sum;
}

function benchSet(set, op, values, n) {
  let sum = 0;
  if (op !== 'set') {
    for (let i = 0; i < n; i++) set.add(values[i]);
  }
  bench.start();
  if (op === 'set') {
    for (let i = 0; i < n; i++) set.add(values[i]);
  } else if (op === 'replace') {
    for (let i = 0; i < n; i++) {
      set.delete(values[i]);
      set.add(values[i]);
    }
  } else if (op === 'get') {
    for (let i = 0; i < n; i++) sum += set.has(values[i]) ? 1 : 0;
  } else {
    for (const value of set.values()) sum += value.i;
  }
  bench.end(n);
  return sum;
}

function main({ type, impl, op, n }) {
  const {
    IterableWeakSet,
    WeakValueMap,
  } = require('node:collections/weak');
  const keys = [];
  const values = [];
  for (let i = 0; i < n; i++) {
    keys.push(`key${i}`);
    values.push({ i });
  }
  let sum;
  if (type === 'map') {
    const Class = { strong: Map, WeakRef: WeakRefMap, weak: WeakValueMap }[impl];
    sum = benchMap(new Class(), op, keys, values, n);
  } else {
    const Class = { strong: Set, WeakRef: WeakRefSet, weak: IterableWeakSet }[impl];
    sum = benchSet(new Class(), op, values, n);
  }
  assert.ok(sum >= 0);
}
