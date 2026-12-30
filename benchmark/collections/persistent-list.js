'use strict';

// Compares PersistentList with copying an array for each change, which is how an
// immutable list is usually updated today. Each list starts with `size` items.
//
// get and iterate read items. set replaces an item and push adds one at the
// end, keeping the latest version, so the list grows to size + n items. insert
// adds an item at a random position and removes another one, so that the size
// stays the same. build creates a list with `size` items from an array.
// build-push does so with a push for each item: with a builder for
// PersistentList, and on one array for Array.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['PersistentList', 'Array'],
  op: ['get', 'iterate', 'set', 'push', 'insert', 'build', 'build-push'],
  size: [32, 1024, 65536],
  n: [1e4],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

const impls = {
  PersistentList: {
    create: (items) => {
      const { PersistentList } = require('node:collections/persistent');
      return PersistentList.from(items);
    },
    set: (list, i, value) => list.set(i, value),
    push: (list, value) => list.push(value),
    insert: (list, i, value) => list.splice(i, 0, value),
    remove: (list, i) => list.splice(i, 1),
    build: (items) => {
      const {
        PersistentListBuilder,
      } = require('node:collections/persistent');
      const builder = new PersistentListBuilder();
      for (let i = 0; i < items.length; i++) builder.push(items[i]);
      return builder.freeze();
    },
  },
  Array: {
    create: (items) => items.slice(),
    set: (list, i, value) => list.with(i, value),
    push: (list, value) => [...list, value],
    insert: (list, i, value) => list.toSpliced(i, 0, value),
    remove: (list, i) => list.toSpliced(i, 1),
    build: (items) => {
      const list = [];
      for (let i = 0; i < items.length; i++) list.push(items[i]);
      return list;
    },
  },
};

function main({ impl, op, size, n }) {
  const { create, set, push, insert, remove, build } = impls[impl];
  const items = [];
  for (let i = 0; i < size; i++) items.push(`item${i}`);
  let list = create(items);
  let state = 1;
  // A random position from 0 to size - 1.
  const random = () => {
    state ^= state << 13;
    state ^= state >>> 17;
    state ^= state << 5;
    return (state >>> 0) % size;
  };
  let sum = 0;
  switch (op) {
    case 'get':
      n *= 100;
      bench.start();
      for (let i = 0; i < n; i++) sum += list.at(random()).length;
      bench.end(n);
      break;
    case 'iterate': {
      const reps = Math.ceil(n * 100 / size);
      bench.start();
      for (let i = 0; i < reps; i++) {
        for (const item of list) sum += item.length;
      }
      bench.end(reps * size);
      break;
    }
    case 'set':
      bench.start();
      for (let i = 0; i < n; i++) list = set(list, random(), items[i % size]);
      bench.end(n);
      break;
    case 'push':
      bench.start();
      for (let i = 0; i < n; i++) list = push(list, 'item');
      bench.end(n);
      break;
    case 'insert':
      bench.start();
      for (let i = 0; i < n; i += 2) {
        list = insert(list, random(), 'item');
        list = remove(list, random());
      }
      bench.end(n);
      break;
    default: {
      const run = op === 'build' ? create : build;
      const reps = Math.ceil(n * 10 / size);
      bench.start();
      for (let i = 0; i < reps; i++) list = run(items);
      bench.end(reps * size);
    }
  }
  assert.ok(sum >= 0 && list.at(0) !== undefined);
}
