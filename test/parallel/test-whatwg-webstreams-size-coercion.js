'use strict';

const common = require('../common');
const assert = require('node:assert');
const { Writable } = require('node:stream');
const {
  ByteLengthQueuingStrategy,
  CountQueuingStrategy,
  ReadableStream,
  WritableStream,
} = require('node:stream/web');
const { setImmediate } = require('node:timers/promises');

// Brand check on ByteLengthQueuingStrategy.prototype.size and
// CountQueuingStrategy.prototype.size.
{
  assert.throws(
    () => Reflect.get(ByteLengthQueuingStrategy.prototype, 'size', {}),
    { name: 'TypeError' },
  );
  assert.throws(
    () => Reflect.get(CountQueuingStrategy.prototype, 'size', {}),
    { name: 'TypeError' },
  );

  const byteStrategy = new ByteLengthQueuingStrategy({ highWaterMark: 16 });
  assert.strictEqual(typeof byteStrategy.size, 'function');
  assert.strictEqual(byteStrategy.size.name, 'size');

  const countStrategy = new CountQueuingStrategy({ highWaterMark: 16 });
  assert.strictEqual(typeof countStrategy.size, 'function');
  assert.strictEqual(countStrategy.size.name, 'size');
}

// WritableStream writer.write() on the idle fast path must reject and error
// the stream (not throw synchronously) when size() returns an uncoercible value
// such as a BigInt.
(async () => {
  const sinkWrite = common.mustNotCall();
  const writable = new WritableStream(
    { write: sinkWrite },
    { size() { return 1n; } },
  );
  const writer = writable.getWriter();
  await writer.ready;

  const writePromise = writer.write('chunk');
  await assert.rejects(writePromise, { name: 'TypeError' });
  await assert.rejects(writer.closed, { name: 'TypeError' });
})().then(common.mustCall());

// WritableStream writer.write() must reject and error the stream when size()
// returns an object whose valueOf() throws.
(async () => {
  const err = new Error('valueOf boom');
  const sinkWrite = common.mustNotCall();
  const writable = new WritableStream(
    { write: sinkWrite },
    {
      size() {
        return {
          valueOf() {
            throw err;
          },
        };
      },
    },
  );
  const writer = writable.getWriter();
  await writer.ready;

  const writePromise = writer.write('chunk');
  await assert.rejects(writePromise, err);
  await assert.rejects(writer.closed, err);
})().then(common.mustCall());

// Numeric coercion of size() return value happens during GetChunkSize, before
// checking whether the writer is still attached to the stream.
(async () => {
  const sinkWrite = common.mustNotCall();
  let writer;
  const writable = new WritableStream(
    { write: sinkWrite },
    {
      size() {
        return {
          valueOf() {
            writer.releaseLock();
            return 1;
          },
        };
      },
    },
  );
  writer = writable.getWriter();
  await writer.ready;

  const writePromise = writer.write('chunk');
  await assert.rejects(writePromise, { name: 'TypeError' });
  assert.strictEqual(writable.locked, false);
})().then(common.mustCall());

// Numeric coercion of size() return value happens before checking whether the
// stream is still writable.
(async () => {
  const err = new Error('errored in valueOf');
  const sinkWrite = common.mustNotCall();
  let controller;
  const writable = new WritableStream(
    {
      start(c) { controller = c; },
      write: sinkWrite,
    },
    {
      size() {
        return {
          valueOf() {
            controller.error(err);
            return 1;
          },
        };
      },
    },
  );
  const writer = writable.getWriter();
  await writer.ready;

  const writePromise = writer.write('chunk');
  await assert.rejects(writePromise, err);
  await assert.rejects(writer.closed, err);
})().then(common.mustCall());

// ByteLengthQueuingStrategy fast path must also coerce inside GetChunkSize.
(async () => {
  const sinkWrite = common.mustNotCall();
  const writable = new WritableStream(
    { write: sinkWrite },
    new ByteLengthQueuingStrategy({ highWaterMark: 16 }),
  );
  const writer = writable.getWriter();
  await writer.ready;

  const writePromise = writer.write({ byteLength: 1n });
  await assert.rejects(writePromise, { name: 'TypeError' });
  await assert.rejects(writer.closed, { name: 'TypeError' });
})().then(common.mustCall());

// ReadableStream.enqueue() must coerce size() and byteSizeFunction return
// values inside the enqueue try/catch, erroring the stream on TypeError.
(async () => {
  let controller;
  const readable = new ReadableStream(
    { start(c) { controller = c; } },
    { size() { return 1n; } },
  );
  assert.throws(() => controller.enqueue('chunk'), { name: 'TypeError' });
  await assert.rejects(readable.getReader().closed, { name: 'TypeError' });
})().then(common.mustCall());

(async () => {
  let controller;
  const readable = new ReadableStream(
    { start(c) { controller = c; } },
    new ByteLengthQueuingStrategy({ highWaterMark: 16 }),
  );
  assert.throws(
    () => controller.enqueue({ byteLength: 1n }),
    { name: 'TypeError' },
  );
  await assert.rejects(readable.getReader().closed, { name: 'TypeError' });
})().then(common.mustCall());

// pipeTo() with size() returning a BigInt must reject cleanly, unlock both
// streams, and leave no unhandled rejections (buffered source fast path).
(async () => {
  const sinkWrite = common.mustNotCall();
  const readable = new ReadableStream({
    start(controller) {
      controller.enqueue('chunk');
      controller.close();
    },
  });
  const writable = new WritableStream(
    { write: sinkWrite },
    { size() { return 1n; } },
  );

  // Let the destination start so the write takes the idle fast path.
  await setImmediate();

  await assert.rejects(readable.pipeTo(writable), { name: 'TypeError' });
  assert.strictEqual(readable.locked, false);
  assert.strictEqual(writable.locked, false);
})().then(common.mustCall());

// pipeTo() with pull-driven source and throwing valueOf() in size() must
// reject cleanly and unlock both streams.
(async () => {
  const err = new Error('pipeTo valueOf boom');
  const sinkWrite = common.mustNotCall();
  let sent = false;
  const readable = new ReadableStream({
    pull(controller) {
      if (!sent) {
        sent = true;
        controller.enqueue('chunk');
      } else {
        controller.close();
      }
    },
  });
  const writable = new WritableStream(
    { write: sinkWrite },
    {
      size() {
        return {
          valueOf() {
            throw err;
          },
        };
      },
    },
  );

  await assert.rejects(readable.pipeTo(writable), err);
  assert.strictEqual(readable.locked, false);
  assert.strictEqual(writable.locked, false);
})().then(common.mustCall());

// Writable.fromWeb() adapter (which uses writableStreamDefaultWriterWriteWithRequest)
// must propagate size() coercion errors through the stream error path cleanly.
(async () => {
  const sinkWrite = common.mustNotCall();
  const webWritable = new WritableStream(
    { write: sinkWrite },
    { size() { return 1n; } },
  );
  const nodeWritable = Writable.fromWeb(webWritable, { objectMode: true });

  await new Promise((resolve) => {
    nodeWritable.on('error', common.mustCall((err) => {
      assert.strictEqual(err.name, 'TypeError');
      resolve();
    }));
    nodeWritable.write('chunk');
  });
})().then(common.mustCall());
