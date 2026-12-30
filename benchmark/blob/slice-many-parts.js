'use strict';
const common = require('../common.js');
const { Blob } = require('node:buffer');
const assert = require('assert');

const bench = common.createBenchmark(main, {
  n: [1e4],
  parts: [1, 64, 8192, 32768],
  position: ['first', 'middle', 'last'],
});

function main({ n, parts, position }) {
  const blob = new Blob(Array(parts).fill('abcd'));
  const index = { first: 0, middle: Math.floor(parts / 2), last: parts - 1 }[position];
  const start = index * 4 + 1;
  let size = 0;
  bench.start();
  for (let i = 0; i < n; i++) {
    size += blob.slice(start, start + 2).size;
  }
  bench.end(n);
  assert.strictEqual(size, 2 * n);
}
