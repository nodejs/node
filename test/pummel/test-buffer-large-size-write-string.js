'use strict';
const common = require('../common');

// Regression test for the string-write fast API with Buffers larger than
// 4 GiB. Offsets and lengths were passed to the fast call as uint32_t, which
// wrapped them, and a CHECK then aborted the process.
common.skipIf32Bits();

const assert = require('node:assert');

const size = 2 ** 32 + 4096;

let buf;
try {
  buf = Buffer.alloc(size);
} catch (e) {
  if (
    e.code === 'ERR_MEMORY_ALLOCATION_FAILED' ||
    /Array buffer allocation failed/.test(e.message)
  ) {
    common.skip('insufficient memory for Buffer.alloc');
  }
  throw e;
}

// Run enough iterations for V8 to tier up and call the fast API function.
const hot = 200_000;
for (const encoding of ['utf8', 'latin1', 'ascii']) {
  // More than 4 GiB remain after the offset.
  for (let i = 0; i < hot; i++) {
    assert.strictEqual(buf.write('abc', 0, encoding), 3);
  }
  assert.strictEqual(buf.toString('latin1', 0, 3), 'abc');

  // The offset itself is larger than 4 GiB. A wrapped offset would write at
  // index 32 instead.
  for (let i = 0; i < hot; i++) {
    assert.strictEqual(buf.write('xyz', 2 ** 32 + 32, encoding), 3);
  }
  assert.strictEqual(buf.toString('latin1', 2 ** 32 + 32, 2 ** 32 + 35), 'xyz');
  assert.strictEqual(buf.toString('latin1', 32, 35), '\0\0\0');
}
