'use strict';
const common = require('../common.js');
const { setMaxListeners } = require('events');

// Adds and removes one listener on a target that already has `listeners` other
// ones, like an operation that listens to a long-lived, shared AbortSignal.
const bench = common.createBenchmark(main, {
  n: [1e5],
  listeners: [0, 8, 24, 48, 256, 2048],
});

function main({ n, listeners }) {
  const target = new EventTarget();
  setMaxListeners(0, target);
  for (let i = 0; i < listeners; i++)
    target.addEventListener('abort', () => {});

  bench.start();
  for (let i = 0; i < n; i++) {
    const listener = () => i;
    target.addEventListener('abort', listener);
    target.removeEventListener('abort', listener);
  }
  bench.end(n);
}
