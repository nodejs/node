'use strict';
const common = require('../common.js');
const bench = common.createBenchmark(main, {
  n: [12e5],
  als: [0, 1],
});

function main({ n, als }) {
  if (als) {
    const { AsyncLocalStorage } = require('async_hooks');
    // Run the benchmark inside an AsyncLocalStorage context.
    new AsyncLocalStorage().run({}, () => start(n));
  } else {
    start(n);
  }
}

function start(n) {
  let counter = n;
  bench.start();
  queueMicrotask(onNextTick);
  function onNextTick() {
    if (--counter)
      queueMicrotask(onNextTick);
    else
      bench.end(n);
  }
}
