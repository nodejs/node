'use strict';
require('../common');
const assert = require('assert');
const { WASI } = require('wasi');

// Empty argument and environment lists should succeed without writing data.
const UVWASI_EOVERFLOW = 61;

function checkGet(buffer, sizesGet, get, expected) {
  buffer.fill(0xff, 0, 16);
  assert.strictEqual(sizesGet(0, 4), 0);
  assert.strictEqual(buffer.readUInt32LE(0), expected ? 1 : 0);
  assert.strictEqual(buffer.readUInt32LE(4), expected.length);

  assert.strictEqual(get(8, 12), 0);
  if (expected) {
    assert.strictEqual(buffer.readUInt32LE(8), 12);
    assert.strictEqual(buffer.toString('utf8', 12, 12 + expected.length),
                       expected);
  } else {
    assert.deepStrictEqual(buffer.subarray(8, 16), Buffer.alloc(8, 0xff));
    assert.strictEqual(get(buffer.length + 1, 12), UVWASI_EOVERFLOW);
    assert.strictEqual(get(8, buffer.length + 1), UVWASI_EOVERFLOW);
  }
}

for (const args of [[], ['ls']]) {
  for (const env of [{}, { A: 'B' }]) {
    const wasi = new WASI({ version: 'preview1', args, env });
    const memory = new WebAssembly.Memory({ initial: 1 });
    wasi.initialize({ exports: { memory } });

    const buffer = Buffer.from(memory.buffer);
    const { wasiImport } = wasi;
    checkGet(buffer, wasiImport.args_sizes_get, wasiImport.args_get,
             args.length ? 'ls\0' : '');
    checkGet(buffer, wasiImport.environ_sizes_get, wasiImport.environ_get,
             env.A ? 'A=B\0' : '');
  }
}
