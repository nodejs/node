'use strict';

const common = require('../common');
const { Readable } = require('stream');

const bench = common.createBenchmark(main, {
  depth: [16, 1024, 16384, 65536, 262144],
  n: [5e6],
});

function main({ depth, n }) {
  const chunk = Buffer.alloc(1);
  const stream = new Readable({ highWaterMark: depth, read() {} });

  // Keep a full window of small chunks as the consumer makes progress.
  for (let i = 0; i < depth; i++)
    stream.push(chunk);

  bench.start();
  for (let i = 0; i < n; i++) {
    stream.read(1);
    stream.push(chunk);
  }
  bench.end(n);
}
