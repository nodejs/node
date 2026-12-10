'use strict';

// Companion to test-zlib-arraybuffer-detach.js. That test keeps every
// operation to a single pass; this one covers what happens when the input of
// an asynchronous operation is invalidated between two passes over the same
// chunk, both when the next pass is scheduled right away and when it is
// deferred because of backpressure, plus the staging of resizable output
// buffers.

const common = require('../common');
const assert = require('assert');
const zlib = require('zlib');

// Pseudo-random (incompressible) input, so that a small output chunk fills up
// long before the whole input has been consumed and the chunk needs several
// passes.
function makeInput(size, resizable) {
  const ab = resizable ?
    new ArrayBuffer(size, { maxByteLength: size }) :
    new ArrayBuffer(size);
  const data = Buffer.from(ab);
  let x = 0x12345678;
  for (let i = 0; i < size; i++) {
    x ^= x << 13;
    x ^= x >>> 17;
    x ^= x << 5;
    data[i] = x & 0xff;
  }
  return data;
}

function expectOutOfRange(stream) {
  stream.on('error', common.mustCall((err) => {
    assert.strictEqual(err.code, 'ERR_OUT_OF_RANGE');
    assert.match(err.message, /input buffer is out of bounds/);
  }));
  stream.on('end', common.mustNotCall());
}

// The input is detached or shrunk while the first pass runs. The first pass is
// safe because the input is pinned (or copied), but the next pass for the same
// chunk is scheduled immediately and must fail with a stream error instead of
// throwing from the binding.
for (const [name, resizable, invalidate] of [
  ['detach', false, (input) => input.buffer.transfer(0)],
  ['resize', true, (input) => input.buffer.resize(0)],
]) {
  const stream = zlib.createDeflate({ chunkSize: 1024 });
  expectOutOfRange(stream);
  stream.resume();
  const input = makeInput(256 * 1024, resizable);
  stream.write(input);
  invalidate(input);
  assert.strictEqual(input.length, 0, name);
}

// When the readable side is above its highWaterMark, the next pass is not
// scheduled right away: it is deferred until the consumer reads again. The
// input is detached while the stream is paused there, so the error can only
// come from the deferred pass.
{
  const stream = zlib.createDeflate();
  expectOutOfRange(stream);
  const input = makeInput(stream.readableHighWaterMark * 8, false);
  stream.write(input);

  (function waitForBackpressure() {
    if (!Object.hasOwn(stream, '_read')) {
      setImmediate(waitForBackpressure);
      return;
    }
    // processCallback() replaced _read to resume the work later.
    assert.ok(stream.readableLength >= stream.readableHighWaterMark);
    input.buffer.transfer(0);
    stream.resume();
  })();
}

// A resizable output buffer is staged in engine-owned memory and copied back
// once each pass completes, including passes that produce no output at all.
{
  const chunkSize = 16 * 1024;
  const stream = zlib.createDeflate({ chunkSize });
  const rab = new ArrayBuffer(chunkSize, { maxByteLength: chunkSize });
  stream._outBuffer = Buffer.from(rab);
  const parts = ['The quick ', 'brown fox ', 'jumps over ', 'the lazy dog.'];
  const chunks = [];
  stream.on('data', (chunk) => chunks.push(chunk));
  stream.on('end', common.mustCall(() => {
    assert.strictEqual(zlib.inflateSync(Buffer.concat(chunks)).toString(),
                       parts.join(''));
  }));
  for (const part of parts) stream.write(part);
  stream.end();
}

// A resizable output buffer shrunk to zero while the pass runs: nothing can be
// copied back into it, and the next write on it fails with a stream error.
{
  const chunkSize = 16 * 1024;
  const stream = zlib.createDeflate({ chunkSize });
  const rab = new ArrayBuffer(chunkSize, { maxByteLength: chunkSize });
  stream._outBuffer = Buffer.from(rab);
  stream.on('error', common.mustCall((err) => {
    assert.strictEqual(err.code, 'ERR_OUT_OF_RANGE');
    assert.match(err.message, /output buffer is out of bounds/);
  }));
  stream.on('end', common.mustNotCall());
  stream.write('hello');
  rab.resize(0);
  stream.end();
}

// A failing asynchronous operation releases its staged output buffer and
// still reports the compression error.
{
  const chunkSize = 16 * 1024;
  const stream = zlib.createInflate({ chunkSize });
  const rab = new ArrayBuffer(chunkSize, { maxByteLength: chunkSize });
  stream._outBuffer = Buffer.from(rab);
  stream.on('error', common.mustCall((err) => {
    assert.strictEqual(err.code, 'Z_DATA_ERROR');
  }));
  stream.end(Buffer.from('this is not deflate data'));
}

// The binding also accepts `null` as input for a flush-only asynchronous write,
// in which case only the output buffer is pinned.
{
  const stream = zlib.createDeflate();
  const handle = stream._handle;
  const flush = zlib.constants.Z_SYNC_FLUSH;
  const chunks = [];
  stream.on('data', (chunk) => chunks.push(chunk));
  stream.on('end', common.mustCall(() => {
    assert.strictEqual(zlib.inflateSync(Buffer.concat(chunks)).length, 0);
  }));

  handle.buffer = null;
  handle.cb = common.mustCall(() => {
    assert.ok(stream._outOffset > 0);
    stream.end();
  });
  handle.availOutBefore = stream._chunkSize;
  handle.availInBefore = 0;
  handle.inOff = 0;
  handle.flushFlag = flush;
  handle.write(flush, null, 0, 0, stream._outBuffer, 0, stream._chunkSize);
}
