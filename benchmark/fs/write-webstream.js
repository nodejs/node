'use strict';

const common = require('../common.js');
const fs = require('fs');
const tmpdir = require('../../test/common/tmpdir');
const { Writable } = require('stream');

const bench = common.createBenchmark(main, {
  n: [20],
  size: [32 * 1024 * 1024],
  mode: ['web', 'node'],
});

async function writeChunks(writer, chunk, count) {
  for (let i = 0; i < count; i++) {
    await writer.write(chunk);
  }
  await writer.close();
}

function getWriter(path, mode) {
  if (mode === 'web') {
    return fs.createWebWritable(path).getWriter();
  }
  return Writable.toWeb(fs.createWriteStream(path)).getWriter();
}

async function main({ n, size, mode }) {
  tmpdir.refresh();
  const path = tmpdir.resolve(`.removeme-benchmark-webstream-write-${process.pid}`);
  const chunk = Buffer.alloc(64 * 1024, 0x61);
  const count = Math.floor(size / chunk.length);

  // Warmup with a fresh file.
  const warmup = getWriter(path, mode);
  await writeChunks(warmup, chunk, 1);

  bench.start();
  for (let i = 0; i < n; i++) {
    const writer = getWriter(path, mode);
    await writeChunks(writer, chunk, count);
  }
  bench.end(n);

  fs.unlinkSync(path);
}
