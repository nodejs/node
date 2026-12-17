'use strict';
const common = require('../common.js');
const { AsyncResource } = require('async_hooks');

const bench = common.createBenchmark(main, {
  n: [1e6],
  length: [0, 1, 2, 3, 4, 5],
  thisArg: ['undefined', 'object'],
});

const fns = {
  0: () => 1,
  1: (a) => 1,
  2: (a, b) => 1,
  3: (a, b, c) => 1,
  4: (a, b, c, d) => 1,
  5: (a, b, c, d, e) => 1,
};

function run0(n, fn, self) {
  let sum = 0;
  bench.start();
  for (let i = 0; i < n; i++) {
    const bound = AsyncResource.bind(fn, 'bench', self);
    sum += bound();
  }
  bench.end(n);
  return sum;
}

function run1(n, fn, self) {
  let sum = 0;
  bench.start();
  for (let i = 0; i < n; i++) {
    const bound = AsyncResource.bind(fn, 'bench', self);
    sum += bound(i);
  }
  bench.end(n);
  return sum;
}

function run2(n, fn, self) {
  let sum = 0;
  bench.start();
  for (let i = 0; i < n; i++) {
    const bound = AsyncResource.bind(fn, 'bench', self);
    sum += bound(i, i);
  }
  bench.end(n);
  return sum;
}

function run3(n, fn, self) {
  let sum = 0;
  bench.start();
  for (let i = 0; i < n; i++) {
    const bound = AsyncResource.bind(fn, 'bench', self);
    sum += bound(i, i, i);
  }
  bench.end(n);
  return sum;
}

function run4(n, fn, self) {
  let sum = 0;
  bench.start();
  for (let i = 0; i < n; i++) {
    const bound = AsyncResource.bind(fn, 'bench', self);
    sum += bound(i, i, i, i);
  }
  bench.end(n);
  return sum;
}

function run5(n, fn, self) {
  let sum = 0;
  bench.start();
  for (let i = 0; i < n; i++) {
    const bound = AsyncResource.bind(fn, 'bench', self);
    sum += bound(i, i, i, i, i);
  }
  bench.end(n);
  return sum;
}

const runners = { 0: run0, 1: run1, 2: run2, 3: run3, 4: run4, 5: run5 };

function main({ n, length, thisArg }) {
  const fn = fns[length];
  const self = thisArg === 'object' ? {} : undefined;
  const sum = runners[length](n, fn, self);
  if (sum !== n) throw new Error('unexpected result');
}
