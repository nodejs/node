'use strict';

const common = require('../common');
const { Readable } = require('stream');

const bench = common.createBenchmark(main, {
  size: [1024, 16384, 65536],
  n: [1e6],
});

function main({ size, n }) {
  const stream = new Readable({ read() {} });
  const chunk = Buffer.alloc(size);
  let count = 0;

  function batch() {
    // Include deferred notifications without building an unbounded tick queue.
    const end = Math.min(count + 256, n);
    while (count < end) {
      stream.push(chunk);
      if (stream.read() !== chunk)
        throw new Error('Unexpected chunk');
      count++;
    }
    setImmediate(count === n ? done : batch);
  }

  function done() {
    bench.end(n);
  }

  bench.start();
  batch();
}
