// Flags: --expose-internals
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { createBlobReaderStream } = require('internal/blob');

function createMockReader(buffer) {
  let sent = false;
  return {
    pull(cb) {
      if (!sent) {
        sent = true;
        cb(1, buffer);
      } else {
        cb(0, undefined);
      }
    },
    setWakeup() {},
  };
}

(async () => {
  // Empty SharedArrayBuffer should be skipped without throwing on
  // ArrayBuffer.prototype.byteLength incompatible receiver.
  const emptySabStream = createBlobReaderStream(
    createMockReader(new SharedArrayBuffer(0)),
  );
  const emptyChunks = [];
  for await (const chunk of emptySabStream) {
    emptyChunks.push(chunk);
  }
  assert.strictEqual(emptyChunks.length, 0);

  // Non-empty SharedArrayBuffer should reach ReadableByteStreamController.enqueue
  // and reject with ERR_INVALID_ARG_VALUE rather than an incompatible receiver TypeError.
  const sabStream = createBlobReaderStream(
    createMockReader(new SharedArrayBuffer(16)),
  );
  await assert.rejects(
    async () => {
      for await (const chunk of sabStream) {
        assert.fail(`Unexpected chunk: ${chunk}`);
      }
    },
    {
      name: 'TypeError',
      code: 'ERR_INVALID_ARG_VALUE',
    },
  );

  // Detached ArrayBuffer has byteLength 0 and should be skipped cleanly.
  const detached = new ArrayBuffer(16);
  detached.transfer();
  const detachedStream = createBlobReaderStream(createMockReader(detached));
  const detachedChunks = [];
  for await (const chunk of detachedStream) {
    detachedChunks.push(chunk);
  }
  assert.strictEqual(detachedChunks.length, 0);
})().then(common.mustCall());
