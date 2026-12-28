'use strict';

// A ZLIB init hook can change the window in the header before the native
// handle reads it. Use a fresh process so there is no cached inflate handle.
require('../common');
const assert = require('assert');
const { createHook } = require('async_hooks');
const zlib = require('zlib');

// A repeat distance greater than the smaller window crosses the chunk boundary.
const input = Buffer.alloc(65536);
for (let i = 0; i < 4096; i++)
  input[i] = (i * i * 31 + i * 7) >>> 3;
for (let i = 4096; i < input.length; i++)
  input[i] = input[i - 4096];

for (const method of ['inflateSync', 'unzipSync']) {
  const compressed = zlib.deflateSync(input);
  const hook = createHook({
    init(id, type) {
      if (type === 'ZLIB') {
        compressed[0] = 0x08;
        compressed[1] = 31 - ((compressed[0] << 8) % 31);
      }
    },
  }).enable();
  try {
    assert.throws(() => zlib[method](compressed, { maxOutputLength: input.length }), {
      code: 'Z_DATA_ERROR',
    });
  } finally {
    hook.disable();
  }
}
