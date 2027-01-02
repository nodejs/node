'use strict';

const common = require('../common');
const assert = require('assert');
const zlib = require('zlib');
const { setTimeout: delay } = require('timers/promises');

const uncompressedSize = 16 * 1024 * 1024; // 16 MiB
const source = Buffer.alloc(uncompressedSize);

const formats = [
  ['deflate', zlib.deflateSync(source)],
  ['deflate-raw', zlib.deflateRawSync(source)],
  ['gzip', zlib.gzipSync(source)],
  ['brotli', zlib.brotliCompressSync(source)],
];

// Verify that DecompressionStream pauses output production when the readable
// side has backpressure, instead of buffering the full expanded payload.
async function testPausedReaderBackpressure(format, compressed) {
  const ds = new DecompressionStream(format);
  const writer = ds.writable.getWriter();
  const reader = ds.readable.getReader();

  const beforeArrayBuffers = process.memoryUsage().arrayBuffers;
  let writeSettled = false;
  const writePromise = writer.write(compressed).then(
    () => { writeSettled = true; },
    () => { writeSettled = true; },
  );

  // Allow any microtasks/timers to run while the reader is paused.
  await delay(50);

  // The write must remain pending while the readable side is not consumed.
  assert.strictEqual(
    writeSettled,
    false,
    format + ': write should pause under readable backpressure',
  );

  // Buffered output should stay far below the full 16 MiB expanded size.
  const delta = process.memoryUsage().arrayBuffers - beforeArrayBuffers;
  assert.ok(
    delta < 4 * 1024 * 1024,
    format + ': expected bounded buffering under backpressure, got ' + delta + ' bytes',
  );

  // Cancelling the reader must cleanly abort decompression and settle the write.
  await reader.cancel(new Error('stop'));
  await writePromise;
  assert.strictEqual(writeSettled, true);
}

// Verify that reading all chunks drains the full payload accurately under
// incremental backpressure.
async function testFullDecompression(format, compressed) {
  const ds = new DecompressionStream(format);
  const writer = ds.writable.getWriter();
  const writePromise = writer.write(compressed);
  const closePromise = writer.close();

  let total = 0;
  for await (const chunk of ds.readable) {
    total += chunk.byteLength;
  }

  await Promise.all([writePromise, closePromise]);
  assert.strictEqual(total, uncompressedSize);
}

// Verify that cancelling after consuming a few chunks stops cleanly.
async function testCancelMidStream(format, compressed) {
  const ds = new DecompressionStream(format);
  const writer = ds.writable.getWriter();
  const reader = ds.readable.getReader();

  const writePromise = writer.write(compressed).catch(() => {});

  const first = await reader.read();
  assert.strictEqual(first.done, false);
  assert.ok(first.value.byteLength > 0);

  const second = await reader.read();
  assert.strictEqual(second.done, false);
  assert.ok(second.value.byteLength > 0);

  await reader.cancel(new Error('early stop'));
  await writePromise;
}

// Verify backpressure when the compressed input exceeds kInputSliceSize (64 KiB).
async function testLargeCompressedInputBackpressure() {
  const largeCompressed = zlib.deflateSync(Buffer.alloc(80 * 1024 * 1024));
  assert.ok(largeCompressed.byteLength > 65536);

  const ds = new DecompressionStream('deflate');
  const writer = ds.writable.getWriter();
  const reader = ds.readable.getReader();

  const beforeArrayBuffers = process.memoryUsage().arrayBuffers;
  let writeSettled = false;
  const writePromise = writer.write(largeCompressed).then(
    () => { writeSettled = true; },
    () => { writeSettled = true; },
  );

  await delay(50);
  assert.strictEqual(writeSettled, false);

  const delta = process.memoryUsage().arrayBuffers - beforeArrayBuffers;
  assert.ok(
    delta < 8 * 1024 * 1024,
    'large input: expected bounded buffering, got ' + delta + ' bytes',
  );

  await reader.cancel(new Error('stop'));
  await writePromise;
}

(async () => {
  for (const [format, compressed] of formats) {
    await testPausedReaderBackpressure(format, compressed);
    await testFullDecompression(format, compressed);
    await testCancelMidStream(format, compressed);
  }
  await testLargeCompressedInputBackpressure();
})().then(common.mustCall());
