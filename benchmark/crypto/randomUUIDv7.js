'use strict';

const common = require('../common.js');
const { randomUUIDv7 } = require('crypto');

const bench = common.createBenchmark(main, {
  n: [1e7],
  disableEntropyCache: [false, true],
});

function main({ n, disableEntropyCache }) {
  bench.start();
  for (let i = 0; i < n; ++i)
    randomUUIDv7({ disableEntropyCache });
  bench.end(n);
}
