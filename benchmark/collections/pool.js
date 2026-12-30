'use strict';

// Compares allocating an object for each use and dropping it ('new') with
// acquiring it from an ObjectPool and releasing it ('pool', and 'checked'
// for an ObjectPool with checks: 'release'), and with the hand-written pool
// people write today, an Array used as a stack ('array').
// object is a medium-sized object with eight fields that reset() clears.
// typedarray is a Float64Array of `length` elements that reset() zeroes.
// live is the number of objects in use at the same time.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  impl: ['new', 'array', 'pool', 'checked'],
  type: ['object', 'typedarray'],
  length: [256],
  live: [1, 64],
  n: [1e6],
}, {
  flags: ['--experimental-collections', '--no-warnings'],
});

class Medium {
  constructor() {
    this.a = 0;
    this.b = 0;
    this.c = 0;
    this.d = 0;
    this.e = null;
    this.f = null;
    this.g = '';
    this.h = '';
  }
}

function resetMedium(object) {
  object.a = object.b = object.c = object.d = 0;
  object.e = object.f = null;
  object.g = object.h = '';
}

function main({ impl, type, length, live, n }) {
  const { ObjectPool } = require('node:collections/pool');
  const isObject = type === 'object';
  const create = isObject ? () => new Medium() : () => new Float64Array(length);
  const reset = isObject ? resetMedium : (array) => array.fill(0);
  let acquire;
  let release;
  if (impl === 'new') {
    acquire = create;
    release = () => {};
  } else if (impl === 'array') {
    const stack = [];
    acquire = () => (stack.length > 0 ? stack.pop() : create());
    release = (object) => {
      reset(object);
      stack.push(object);
    };
  } else {
    const pool = new ObjectPool({
      create,
      reset,
      checks: impl === 'checked' ? 'release' : 'none',
    });
    acquire = () => pool.acquire();
    release = (object) => pool.release(object);
  }
  const inUse = [];
  for (let i = 0; i < live; i++) inUse.push(acquire());
  let sum = 0;
  bench.start();
  for (let i = 0; i < n; i++) {
    const index = i % live;
    release(inUse[index]);
    const object = acquire();
    if (isObject) {
      object.a = i;
      sum += object.a;
    } else {
      object[i % length] = i;
      sum += object[0];
    }
    inUse[index] = object;
  }
  bench.end(n);
  assert.ok(sum >= 0);
}
