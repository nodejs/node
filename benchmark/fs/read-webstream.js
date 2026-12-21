'use strict';

const common = require('../common.js');
const fs = require('fs');
const tmpdir = require('../../test/common/tmpdir');

const bench = common.createBenchmark(main, {
  n: [20],
  size: [64 * 1024 * 1024],
  mode: ['web', 'node'],
});

function createStream(path, mode) {
  if (mode === 'web') {
    return fs.createWebReadable(path).getReader();
  }
  return require('stream').Readable.toWeb(fs.createReadStream(path)).getReader();
}

async function readAll(reader) {
  let total = 0;
  while (true) {
    const { done, value } = await reader.read();
    if (done) break;
    total += value.byteLength;
  }
  return total;
}

async function main({ n, size, mode }) {
  tmpdir.refresh();
  const path = tmpdir.resolve(`.removeme-benchmark-webstream-read-${process.pid}`);
  fs.writeFileSync(path, Buffer.alloc(size, 0x61));

  // Warmup.
  await readAll(createStream(path, mode));

  bench.start();
  for (let i = 0; i < n; i++) {
    const total = await readAll(createStream(path, mode));
    if (total !== size) throw new Error(`Expected ${size}, got ${total}`);
  }
  bench.end(n);

  fs.unlinkSync(path);
}
