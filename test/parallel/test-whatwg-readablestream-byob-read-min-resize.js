'use strict';

const common = require('../common');
const assert = require('node:assert');
const { ReadableStream } = require('node:stream/web');

// ReadableStreamBYOBReader.prototype.read() must read options.min before
// reading view dimensions so a getter that resizes or detaches a resizable
// ArrayBuffer does not leave stale dimensions in the pull-into descriptor.

// Growing a resizable ArrayBuffer inside options.min getter (Uint8Array).
(async () => {
  const readable = new ReadableStream({
    type: 'bytes',
    pull(controller) {
      controller.byobRequest.view[0] = 0x11;
      controller.byobRequest.view[1] = 0x22;
      controller.byobRequest.respond(2);
    },
  });
  const reader = readable.getReader({ mode: 'byob' });

  const buffer = new ArrayBuffer(1, { maxByteLength: 4 });
  const view = new Uint8Array(buffer);
  const result = await reader.read(view, {
    get min() {
      buffer.resize(2);
      return 2;
    },
  });

  assert.strictEqual(result.done, false);
  assert.strictEqual(result.value.byteLength, 2);
  assert.deepStrictEqual([...result.value], [0x11, 0x22]);
})().then(common.mustCall());

// Growing a resizable ArrayBuffer inside options.min getter (DataView).
(async () => {
  const readable = new ReadableStream({
    type: 'bytes',
    pull(controller) {
      controller.byobRequest.view[0] = 0x33;
      controller.byobRequest.view[1] = 0x44;
      controller.byobRequest.respond(2);
    },
  });
  const reader = readable.getReader({ mode: 'byob' });

  const buffer = new ArrayBuffer(1, { maxByteLength: 4 });
  const view = new DataView(buffer);
  const result = await reader.read(view, {
    get min() {
      buffer.resize(2);
      return 2;
    },
  });

  assert.strictEqual(result.done, false);
  assert.ok(result.value instanceof DataView);
  assert.strictEqual(result.value.byteLength, 2);
  assert.strictEqual(result.value.getUint8(0), 0x33);
  assert.strictEqual(result.value.getUint8(1), 0x44);
})().then(common.mustCall());

// Shrinking a resizable ArrayBuffer to 0 inside options.min getter rejects.
(async () => {
  const readable = new ReadableStream({ type: 'bytes' });
  const reader = readable.getReader({ mode: 'byob' });

  const buffer = new ArrayBuffer(4, { maxByteLength: 4 });
  const view = new Uint8Array(buffer);
  await assert.rejects(
    reader.read(view, {
      get min() {
        buffer.resize(0);
        return 1;
      },
    }),
    { code: 'ERR_INVALID_STATE' },
  );
})().then(common.mustCall());

// Shrinking a resizable ArrayBuffer below min inside options.min getter rejects.
(async () => {
  const readable = new ReadableStream({ type: 'bytes' });
  const reader = readable.getReader({ mode: 'byob' });

  const buffer = new ArrayBuffer(4, { maxByteLength: 4 });
  const view = new Uint8Array(buffer);
  await assert.rejects(
    reader.read(view, {
      get min() {
        buffer.resize(1);
        return 2;
      },
    }),
    { code: 'ERR_OUT_OF_RANGE' },
  );
})().then(common.mustCall());

// Detaching the ArrayBuffer inside options.min getter rejects cleanly.
(async () => {
  const readable = new ReadableStream({ type: 'bytes' });
  const reader = readable.getReader({ mode: 'byob' });

  const buffer = new ArrayBuffer(4);
  const view = new Uint8Array(buffer);
  await assert.rejects(
    reader.read(view, {
      get min() {
        buffer.transfer();
        return 1;
      },
    }),
    { code: 'ERR_INVALID_STATE' },
  );
})().then(common.mustCall());
