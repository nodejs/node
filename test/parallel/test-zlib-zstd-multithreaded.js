'use strict';

// Zstd compression with ZSTD_c_nbWorkers >= 1 must not drop input.

const common = require('../common');
const assert = require('assert');
const zlib = require('zlib');
const { Readable } = require('stream');
const { pipeline } = require('stream/promises');

const { ZSTD_c_nbWorkers, ZSTD_c_jobSize } = zlib.constants;

try {
  zlib.zstdCompressSync('', { params: { [ZSTD_c_nbWorkers]: 1 } });
} catch (err) {
  // The bundled zstd is always built with multithreading; a shared one may not.
  if (!process.config.variables.node_shared_zstd) throw err;
  common.skip('libzstd built without multithreading support');
}

// Smallest allowed job size; input longer than one job triggers the bug.
const jobSize = 512 * 1024;
const params = { [ZSTD_c_nbWorkers]: 2, [ZSTD_c_jobSize]: jobSize };
const input = Buffer.alloc(3 * jobSize);
for (let i = 0; i < input.length; i++) input[i] = (i * 7) ^ (i >> 10);

function assertRoundTrips(compressed) {
  const decompressed = zlib.zstdDecompressSync(compressed);
  assert.strictEqual(decompressed.length, input.length);
  assert(decompressed.equals(input));
}

zlib.zstdCompress(input, { params }, common.mustSucceed(assertRoundTrips));

(async () => {
  const writeSize = jobSize / 2 + 1000;
  const chunks = [];
  for (let off = 0; off < input.length; off += writeSize) {
    chunks.push(input.subarray(off, off + writeSize));
  }
  const output = [];
  await pipeline(
    Readable.from(chunks),
    zlib.createZstdCompress({ params }),
    async function(source) {
      for await (const chunk of source) output.push(chunk);
    },
  );
  assertRoundTrips(Buffer.concat(output));
})().then(common.mustCall());
