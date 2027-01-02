'use strict';

// If the destination of a generator or a web stream closes before the source
// has completed, pipeline() has to clean up the source and call back. It must
// not wait until the source has more data, which may never happen.

const common = require('../common');
const assert = require('assert');
const { once } = require('events');
const net = require('net');
const { PassThrough, Readable, Writable, pipeline, promises } = require('stream');
const { setTimeout: sleep } = require('timers/promises');

const premature = { code: 'ERR_STREAM_PREMATURE_CLOSE' };

function quiet() {
  return new Readable({ read() {} })
    .on('close', common.mustCall());
}

function quietWeb() {
  return new ReadableStream({ cancel: common.mustCall() });
}

function sink() {
  return new Writable({ write(chunk, encoding, callback) { callback(); } });
}

async function* passThrough(source) {
  yield* source;
}

function expectClose(expected, ...streams) {
  pipeline(...streams, common.mustCall((err) => {
    assert.strictEqual(err?.code, expected.code);
    assert.strictEqual(err.name, expected.name ?? 'Error');
  }));
}

// The destination closes while the pipeline waits for its source.
for (const stages of [
  () => [quiet(), passThrough],
  () => [quiet(), passThrough, passThrough],
  () => [quiet(), passThrough, new PassThrough(), passThrough],
  () => [quiet(), new TransformStream()],
  () => [quiet(), passThrough, new TransformStream()],
  () => [quiet(), new TransformStream(), new PassThrough()],
  () => [quietWeb()],
  () => [quietWeb(), new TransformStream()],
  () => [quietWeb(), new PassThrough()],
]) {
  const destination = sink();
  expectClose(premature, ...stages(), destination);
  setImmediate(() => destination.destroy());
}

// The same with an error.
for (const source of [quiet, quietWeb]) {
  const destination = sink();
  const error = new Error('boom');
  pipeline(
    source(),
    new TransformStream(),
    destination,
    common.mustCall((err) => assert.strictEqual(err, error)),
  );
  setImmediate(() => destination.destroy(error));
}

// The destination is a web stream.
for (const stages of [
  () => [quiet()],
  () => [quiet(), passThrough],
  () => [quietWeb()],
  () => [quietWeb(), new TransformStream()],
]) {
  let controller;
  const error = new Error('boom');
  pipeline(
    ...stages(),
    new WritableStream({ start(c) { controller = c; } }),
    common.mustCall((err) => assert.strictEqual(err, error)),
  );
  setImmediate(() => controller.error(error));
}

// The destination is a web stream that is busy when the pipeline is aborted.
{
  const ac = new AbortController();
  promises.pipeline(
    new Readable({ read() { this.push('a'); } }).on('close', common.mustCall()),
    new WritableStream({
      write: (chunk, { signal }) => once(signal, 'abort'),
      abort: common.mustCall(),
    }),
    { signal: ac.signal },
  ).catch(common.mustCall((err) => assert.strictEqual(err.name, 'AbortError')));
  setImmediate(() => ac.abort());
}

// A generator without a stream as its source is told through the signal. The
// pipeline still reports why the destination has closed.
{
  const destination = sink();
  expectClose(premature, async function*({ signal }) {
    yield 'a';
    await sleep(2 ** 30, undefined, { signal });
  }, destination);
  setImmediate(() => destination.destroy());
}

// The destination was ended by somebody else, there is no error and there is
// going to be no 'drain'.
for (const source of [
  async function*() { yield 'a'; },
  new ReadableStream({
    pull(controller) { controller.enqueue('a'); },
    cancel: common.mustCall(),
  }),
]) {
  const destination = sink();
  destination.end();
  expectClose(premature, source, destination);
}

// A socket ends itself when the peer has ended the connection.
{
  const server = net.createServer(common.mustCall((socket) => {
    const source = new Readable({
      read() { setImmediate(() => this.push('a')); },
    }).on('close', common.mustCall());
    socket.resume();
    pipeline(source, passThrough, socket, common.mustCall((err) => {
      assert.ok(err);
      server.close();
    }));
  }));
  server.listen(0, common.mustCall(() => {
    net.connect(server.address().port).resume().end();
  }));
}

// A generator that ends the destination as its last step is not an error.
{
  const destination = sink();
  pipeline(async function*() {
    yield 'a';
    destination.end();
  }, destination, common.mustSucceed());
}

// Nor is it an error if the destination closes after it was ended.
for (const source of [
  () => passThrough(['a', 'b']),
  () => new Response('ab').body,
]) {
  const destination = sink();
  pipeline(source(), destination, common.mustSucceed());
}
