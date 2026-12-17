'use strict';

const common = require('../common.js');
const bench = common.createBenchmark(main, {
  n: [4e5],
  als: [0, 1],
});

function main({ n, als }) {
  if (als) {
    const { AsyncLocalStorage } = require('async_hooks');
    // Run the benchmark inside an AsyncLocalStorage context
    new AsyncLocalStorage().run({}, () => queue(n));
  } else {
    queue(n);
  }
}

function queue(n) {
  let j = 0;

  function cb() {
    j++;
    if (j === n)
      bench.end(n);
  }

  bench.start();
  for (let i = 0; i < n; i++) {
    queueMicrotask(cb);
  }
}
