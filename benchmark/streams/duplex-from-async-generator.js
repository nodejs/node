'use strict';

const common = require('../common.js');
const assert = require('node:assert');
const { Duplex, finished } = require('node:stream');

const bench = common.createBenchmark(main, {
  n: [1e6],
});

function main({ n }) {
  const duplex = Duplex.from(async function* (source) {
    for await (const chunk of source) {
      yield chunk;
    }
  });

  let written = 0;
  let received = 0;
  duplex.on('data', () => received++);
  duplex.on('drain', write);
  finished(duplex, (err) => {
    assert.ifError(err);
    assert.strictEqual(received, n);
    bench.end(n);
  });

  bench.start();
  write();

  function write() {
    while (written < n) {
      if (!duplex.write(written++)) return;
    }
    duplex.end();
  }
}
