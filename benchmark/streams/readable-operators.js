'use strict';

const common = require('../common.js');
const assert = require('node:assert');
const { Readable } = require('node:stream');

const bench = common.createBenchmark(main, {
  method: ['some', 'every', 'find', 'forEach'],
  n: [1e6],
});

async function main({ method, n }) {
  const stream = new Readable({ objectMode: true, read() {} });
  for (let i = 1; i <= n; i++) {
    stream.push(i);
  }
  stream.push(null);

  let count = 0;

  // Make the short-circuiting methods visit every chunk.
  function isLast(chunk) {
    count++;
    return chunk === n;
  }

  const cases = {
    some: { fn: isLast, expected: true },
    every: {
      fn(chunk) {
        count++;
        return chunk !== n;
      },
      expected: false,
    },
    find: { fn: isLast, expected: n },
    forEach: {
      fn() {
        count++;
      },
      expected: undefined,
    },
  };
  const { fn, expected } = cases[method];

  bench.start();
  const result = await stream[method](fn);
  bench.end(n);

  assert.strictEqual(result, expected);
  assert.strictEqual(count, n);
}
