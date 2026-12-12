'use strict';
const common = require('../common');

// Regression test for ReadableStream BYOB reads into a view whose offset into
// the underlying ArrayBuffer is larger than 4 GiB. The offset was passed to
// the native copy as a uint32_t and failed a CHECK.
common.skipIf32Bits();

const assert = require('node:assert');
const { ReadableStream } = require('node:stream/web');

const offset = 2 ** 32 + 8;

let ab;
try {
  ab = new ArrayBuffer(2 ** 32 + 64);
} catch (e) {
  if (/Array buffer allocation failed/.test(e.message)) {
    common.skip('insufficient memory for ArrayBuffer');
  }
  throw e;
}

const stream = new ReadableStream({
  type: 'bytes',
  start(controller) {
    controller.enqueue(new Uint8Array([1, 2, 3, 4]));
    controller.close();
  },
});

(async () => {
  const reader = stream.getReader({ mode: 'byob' });
  const { value } = await reader.read(new Uint8Array(ab, offset, 16));
  // The read transfers the buffer, so inspect the returned view.
  assert.strictEqual(value.byteOffset, offset);
  assert.strictEqual(value.length, 4);
  assert.deepStrictEqual([...value], [1, 2, 3, 4]);
  assert.strictEqual(value.buffer.byteLength, 2 ** 32 + 64);
})().then(common.mustCall());
