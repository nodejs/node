// Copyright Node.js contributors. All rights reserved.
//
// Permission is hereby granted, free of charge, to any person obtaining a
// copy of this software and associated documentation files (the
// "Software"), to deal in the Software without restriction, including
// without limitation the rights to use, copy, modify, merge, publish,
// distribute, sublicense, and/or sell copies of the Software, and to permit
// persons to whom the Software is furnished to do so, subject to the
// following conditions:
//
// The above copyright notice and this permission notice shall be included
// in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
// OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
// MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN
// NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
// DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
// OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
// USE OR OTHER DEALINGS IN THE SOFTWARE.

'use strict';

require('../common');
const assert = require('assert');
const zlib = require('zlib');

// A non-trivial, multi-block input so round-tripping exercises the incremental
// path rather than a single write.
const inputString = 'The quick brown fox jumps over the lazy dog. '.repeat(200);
const input = Buffer.from(inputString);

// Feed the whole input to the codec, reading into caller-provided output
// buffers that are intentionally too small, and collect the output. A fresh
// output buffer is used for every `process` and `end` call, which is the
// intended contract of the API.
function drive(Compress, input, chunkSize) {
  const codec = new Compress();
  const output = [];
  let inBuf = input;
  let finished = false;

  while (!finished) {
    const out = Buffer.allocUnsafe(chunkSize);
    const { bytesRead, bytesWritten, finished: done } = codec.process(
      inBuf, out, { flush: zlib.constants.Z_NO_FLUSH });
    if (bytesWritten > 0)
      output.push(Buffer.from(out.subarray(0, bytesWritten)));
    inBuf = inBuf.subarray(bytesRead);
    finished = done;

    // Once the input is exhausted and the stream has not already finished,
    // perform the final flush into fresh buffers.
    if (inBuf.length === 0 && !finished) {
      while (true) {
        const tail = Buffer.allocUnsafe(chunkSize);
        const { bytesWritten: w, finished: done2 } = codec.end(tail);
        if (w > 0)
          output.push(Buffer.from(tail.subarray(0, w)));
        if (done2)
          break;
      }
      finished = true;
    }
  }

  return Buffer.concat(output);
}

for (const [name, Compress, Decompress] of [
  ['deflate', zlib.DeflateSync, zlib.InflateSync],
  ['gzip', zlib.GzipSync, zlib.GunzipSync],
  ['deflateRaw', zlib.DeflateRawSync, zlib.InflateRawSync],
  ['unzip', zlib.DeflateSync, zlib.UnzipSync],
  ['brotli', zlib.BrotliCompressSync, zlib.BrotliDecompressSync],
  ['zstd', zlib.ZstdCompressSync, zlib.ZstdDecompressSync],
]) {
  const compressed = drive(Compress, input, 64);
  const decompressed = drive(Decompress, compressed, 64);
  assert.strictEqual(decompressed.toString(), inputString,
                     `round trip failed for ${name}`);
}

// Same round trip, but without caller-provided output buffers: the codec
// allocates its own (pooled) output and returns it in the `buffer` property.
// The second argument is the options object when no output buffer is given.
function driveAlloc(Compress, input) {
  const codec = new Compress();
  const output = [];
  let inBuf = input;
  let finished = false;

  while (!finished) {
    const { bytesRead, bytesWritten, buffer, finished: done } = codec.process(
      inBuf, { flush: zlib.constants.Z_NO_FLUSH });
    assert.strictEqual(buffer.length, bytesWritten);
    if (bytesWritten > 0)
      output.push(buffer);
    inBuf = inBuf.subarray(bytesRead);
    finished = done;

    if (inBuf.length === 0 && !finished) {
      while (true) {
        const { bytesWritten: w, buffer: tail, finished: done2 } = codec.end();
        assert.strictEqual(tail.length, w);
        if (w > 0)
          output.push(tail);
        if (done2)
          break;
      }
      finished = true;
    }
  }

  return Buffer.concat(output);
}

for (const [name, Compress, Decompress] of [
  ['deflate', zlib.DeflateSync, zlib.InflateSync],
  ['gzip', zlib.GzipSync, zlib.GunzipSync],
  ['deflateRaw', zlib.DeflateRawSync, zlib.InflateRawSync],
  ['unzip', zlib.DeflateSync, zlib.UnzipSync],
  ['brotli', zlib.BrotliCompressSync, zlib.BrotliDecompressSync],
  ['zstd', zlib.ZstdCompressSync, zlib.ZstdDecompressSync],
]) {
  const compressed = driveAlloc(Compress, input);
  const decompressed = driveAlloc(Decompress, compressed);
  assert.strictEqual(decompressed.toString(), inputString,
                     `alloc round trip failed for ${name}`);
}

// Calling process(input) with no second argument at all also allocates output.
{
  const codec = new zlib.DeflateSync();
  const r = codec.process(input);
  assert.strictEqual(r.buffer.length, r.bytesWritten);
  const e = codec.end();
  assert.strictEqual(e.buffer.length, e.bytesWritten);
  const back = zlib.inflateSync(Buffer.concat([r.buffer, e.buffer]));
  assert.strictEqual(back.toString(), inputString);
}

// Passing a non-buffer second argument that is not an object is rejected.
{
  const codec = new zlib.DeflateSync();
  assert.throws(() => codec.process(input, 42), {
    code: 'ERR_INVALID_ARG_TYPE',
  });
}

// The no-output path grows its internally-allocated output buffer (instead of
// allocating one 16 KB buffer per chunk), so a result of several megabytes is
// produced with relatively few allocations. Verify the round trip holds for a
// result that spans many chunks.
{
  const big = Buffer.alloc(2 * 1024 * 1024, 0x61);
  const compressed = driveAlloc(zlib.BrotliCompressSync, big);
  assert.ok(compressed.length < big.length);
  const decompressed = driveAlloc(zlib.BrotliDecompressSync, compressed);
  assert.ok(decompressed.equals(big));
}

// The factory functions and the classes are exported.
for (const [name, Ctor] of [
  ['createDeflateSync', zlib.DeflateSync],
  ['createGunzipSync', zlib.GunzipSync],
  ['createBrotliCompressSync', zlib.BrotliCompressSync],
  ['createZstdDecompressSync', zlib.ZstdDecompressSync],
]) {
  assert.strictEqual(typeof zlib[name], 'function', `${name} not exported`);
  assert.ok(zlib[name]() instanceof Ctor);
}

// For decompression, `process` reports `finished: true` once the end of the
// compressed stream is reached, so the caller can stop feeding input.
{
  const compressed = zlib.gzipSync(input);
  const codec = new zlib.GunzipSync();
  const out = Buffer.allocUnsafe(input.length * 2);
  const r = codec.process(compressed, out, { flush: zlib.constants.Z_NO_FLUSH });
  assert.ok(r.bytesWritten > 0);
  assert.strictEqual(r.finished, true);
  assert.strictEqual(out.subarray(0, r.bytesWritten).toString(), inputString);
}

// `process` reports how many input bytes were consumed and how many output
// bytes were written, so a caller can drive the loop itself.
{
  const codec = new zlib.GzipSync();
  const out = Buffer.allocUnsafe(4096);
  const first = codec.process(input, out, { flush: zlib.constants.Z_NO_FLUSH });
  assert.strictEqual(first.bytesRead, input.length);
  assert.ok(first.bytesWritten > 0);
  assert.strictEqual(first.finished, false);

  const tail = Buffer.allocUnsafe(4096);
  const { bytesWritten, finished } = codec.end(tail);
  assert.ok(bytesWritten > 0);
  assert.strictEqual(finished, true);

  const roundTrip = Buffer.concat([out.subarray(0, first.bytesWritten),
                                   tail.subarray(0, bytesWritten)]);
  assert.strictEqual(zlib.gunzipSync(roundTrip).toString(), inputString);
}

// `offset` lets a caller append output into a shared, pooled buffer, avoiding a
// fresh allocation per call.
{
  const codec = new zlib.GzipSync();
  const pool = Buffer.allocUnsafe(1024);
  let poolOffset = 0;
  const r = codec.process(input, pool,
                          { flush: zlib.constants.Z_NO_FLUSH, offset: poolOffset });
  poolOffset += r.bytesWritten;
  const t = codec.end(pool, { offset: poolOffset });
  poolOffset += t.bytesWritten;
  assert.strictEqual(t.finished, true);

  const compressed = pool.subarray(0, poolOffset);

  // Decompress back into another pooled buffer, again using `offset`.
  const decoder = new zlib.GunzipSync();
  const outPool = Buffer.allocUnsafe(input.length * 2);
  let outOffset = 0;
  const dr = decoder.process(compressed, outPool,
                             { flush: zlib.constants.Z_NO_FLUSH, offset: outOffset });
  outOffset += dr.bytesWritten;
  assert.strictEqual(dr.finished, true);
  assert.strictEqual(outPool.subarray(0, outOffset).toString(), inputString);
}

// An offset beyond the output buffer is rejected.
{
  const codec = new zlib.GzipSync();
  assert.throws(() => codec.process(input, Buffer.allocUnsafe(8), { offset: 9 }),
                { code: 'ERR_OUT_OF_RANGE' });
}

// `process` rejects further input once a stream has finished, while `end`
// becomes a no-op.
{
  const codec = new zlib.GzipSync();
  const out = Buffer.allocUnsafe(4096);
  codec.process(input, out, { flush: zlib.constants.Z_NO_FLUSH });
  const { bytesWritten, finished } = codec.end(out);
  assert.strictEqual(finished, true);
  assert.ok(bytesWritten > 0);
  assert.throws(() => codec.process(input, out),
                { code: 'ERR_STREAM_WRITE_AFTER_END' });
  const noop = codec.end(out);
  assert.strictEqual(noop.bytesWritten, 0);
  assert.strictEqual(noop.finished, true);
}

// `reset()` allows reusing the codec for a fresh stream.
{
  const codec = new zlib.GzipSync();
  const out = Buffer.allocUnsafe(4096);
  codec.process(input, out, { flush: zlib.constants.Z_NO_FLUSH });
  codec.end(Buffer.allocUnsafe(4096));
  codec.reset();

  const secondOut = Buffer.allocUnsafe(4096);
  const r = codec.process(input, secondOut, { flush: zlib.constants.Z_NO_FLUSH });
  const tail = Buffer.allocUnsafe(4096);
  const t = codec.end(tail);
  assert.strictEqual(r.finished, false);
  assert.strictEqual(t.finished, true);

  const full = Buffer.concat([
    secondOut.subarray(0, r.bytesWritten),
    tail.subarray(0, t.bytesWritten),
  ]);
  assert.strictEqual(zlib.gunzipSync(full).toString(), inputString);
}

// Truncated input must be reported as an error when the finish flush runs.
{
  const codec = new zlib.GunzipSync();
  const out = Buffer.allocUnsafe(4096);
  const whole = zlib.gzipSync(input);
  const truncated = whole.subarray(0, whole.length - 8);
  assert.throws(() => {
    codec.process(truncated, out, { flush: zlib.constants.Z_NO_FLUSH });
    codec.end(out);
  }, { code: 'Z_BUF_ERROR' });
}

// Closing the codec frees the native handle and subsequent calls throw.
{
  const codec = new zlib.GzipSync();
  codec.close();
  assert.throws(() => codec.process(input, Buffer.allocUnsafe(4096)),
                { code: 'ERR_STREAM_PREMATURE_CLOSE' });
}
