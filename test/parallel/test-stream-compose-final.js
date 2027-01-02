'use strict';

// A composed stream must not finish before all of its streams have, and it must
// not finish if one of them has failed. It has to finish if they were done
// before it was ended.

const common = require('../common');
const assert = require('assert');
const {
  compose,
  finished,
  PassThrough,
  pipeline,
  Readable,
  Transform,
  Writable,
} = require('stream');
const zlib = require('zlib');

function sink(options) {
  return new Writable({
    write(chunk, encoding, callback) { callback(); },
    ...options,
  });
}

function failOnFlush(error, delay = process.nextTick) {
  return new Transform({
    transform(chunk, encoding, callback) { callback(null, chunk); },
    flush(callback) { delay(callback, error); },
  });
}

function source(chunks, delay = (callback) => setImmediate(callback)) {
  return new Readable({
    read() {
      delay(() => this.push(chunks.length ? chunks.shift() : null));
    },
  });
}

// The error of a stream that fails when it is ended is reported, wherever the
// composed stream is used.
for (const delay of [process.nextTick, setImmediate]) {
  for (const tail of [
    () => sink(),
    () => sink({ destroy(err, callback) { setImmediate(callback, err); } }),
    () => new WritableStream(),
    () => async (source) => { for await (const _ of source); },
    () => new PassThrough(),
  ]) {
    const error = new Error('boom');
    const check = common.mustCall((err) => assert.strictEqual(err, error), 3);

    pipeline(source(['a']), compose(failOnFlush(error, delay), tail()), check)
      .resume();

    const composed = compose(failOnFlush(error, delay), tail());
    composed.resume();
    finished(composed, check);
    composed.on('finish', common.mustNotCall());
    composed.on('error', check);
    composed.end('a', common.mustCall((err) => assert.ok(err)));
  }

  // The tail fails itself.
  {
    const error = new Error('boom');
    pipeline(
      source(['a']),
      compose(new PassThrough(), sink({
        final(callback) { delay(callback, error); },
      })),
      common.mustCall((err) => assert.strictEqual(err, error)),
    );
  }

  // The tail has finished before the head fails.
  {
    const error = new Error('boom');
    const first = failOnFlush(error, setImmediate);
    const second = new Transform({
      transform(chunk, encoding, callback) {
        this.push(chunk);
        this.push(null);
        callback();
      },
    });
    const last = sink();
    const composed = compose(first, second, last);
    last.on('finish', common.mustCall(() => composed.end()));
    finished(composed, common.mustCall((err) => assert.strictEqual(err, error)));
    composed.write('a');
  }
}

// A truncated gzip stream.
pipeline(
  source([zlib.gzipSync('hello').subarray(0, 20)]),
  compose(zlib.createGunzip(), sink()),
  common.mustCall((err) => assert.strictEqual(err.code, 'Z_BUF_ERROR')),
);

// A gzip stream that is followed by padding ends before its input does.
for (const tail of [
  () => [new PassThrough()],
  () => [new PassThrough(), new PassThrough()],
  () => [sink()],
]) {
  const data = [zlib.gzipSync('hello'), Buffer.alloc(1), Buffer.alloc(1)];
  pipeline(source(data), compose(zlib.createGunzip(), ...tail()), common.mustSucceed())
    .resume();
}

{
  const data = [zlib.gzipSync('hello'), Buffer.alloc(1), Buffer.alloc(1)];
  const last = new PassThrough({ encoding: 'utf8' });
  pipeline(
    source(data),
    compose(zlib.createGunzip(), new PassThrough()),
    last,
    common.mustSucceed(),
  );
  last.on('data', common.mustCall((chunk) => assert.strictEqual(chunk, 'hello')));
}

// Anything else after the padding is an error, also if the next write waits for
// 'drain'.
for (const size of [1, 64 * 1024]) {
  const data = [zlib.gzipSync('hello')];
  for (let i = 0; i < 4; i++) data.push(Buffer.alloc(size));
  data.push(Buffer.alloc(size, 'A'), Buffer.alloc(size, 'A'));
  pipeline(
    source(data),
    compose(zlib.createGunzip(), new PassThrough()),
    common.mustCall((err) => assert.strictEqual(err.code, 'Z_DATA_ERROR')),
  ).resume();
}

// The head is ended by somebody else while a write waits for 'drain'.
{
  const error = { code: 'ERR_STREAM_PREMATURE_CLOSE' };
  const head = new Transform({
    highWaterMark: 1,
    transform(chunk, encoding, callback) { setImmediate(callback, null, chunk); },
  });
  const composed = compose(head, new PassThrough());
  composed.resume();
  composed.on('error', common.expectsError(error));
  composed.write('a', common.mustSucceed());
  composed.write('b', common.expectsError(error));
  head.end();
}

// 'finish' waits for the last stream.
{
  let done = false;
  const composed = compose(new PassThrough(), sink({
    final(callback) {
      setImmediate(() => {
        done = true;
        callback();
      });
    },
  }));
  composed.on('finish', common.mustCall(() => assert.strictEqual(done, true)));
  composed.end('a');
}
