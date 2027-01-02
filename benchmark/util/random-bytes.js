'use strict';

const common = require('../common.js');

const bench = common.createBenchmark(main, {
  size: [64, 1024, 1024 * 1024],
  compressibility: [0, 0.5],
  n: [1e4],
}, {
  flags: ['--experimental-random'],
});

function main({ size, compressibility, n }) {
  const { SeededRandom } = require('node:util/random');
  const random = new SeededRandom(42);
  const buffer = Buffer.alloc(size);
  const options = { compressibility };

  bench.start();
  for (let i = 0; i < n; i++) random.bytes(buffer, options);
  bench.end(n);
}
