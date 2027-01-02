'use strict';

// If a composed stream that begins or ends with a web stream is destroyed, it
// has to release all of its streams, and it has to emit 'close'.

const common = require('../common');
const assert = require('assert');
const { once } = require('events');
const {
  PassThrough,
  Readable,
  Transform,
  Writable,
  compose,
  pipeline,
} = require('stream');

function* compositions(check) {
  function node(stream) {
    return stream
      .on('error', common.mustCall(check))
      .on('close', common.mustCall());
  }

  function transform() {
    return new TransformStream({
      flush: common.mustNotCall(),
      cancel: common.mustCall(check),
    });
  }

  function sink() {
    return new WritableStream({
      write: (chunk, { signal }) => once(signal, 'abort'),
      close: common.mustNotCall(),
      abort: common.mustCall(check),
    });
  }

  function busyWeb() {
    return new ReadableStream({
      pull(controller) { controller.enqueue('x'); },
      cancel: common.mustCall(),
    });
  }

  const busy = () => node(new Readable({ read() { this.push('x'); } }));
  const idle = () => node(new Readable({ read() {} }));
  const pass = () => node(new PassThrough());

  yield [busy(), transform()];
  yield [idle(), transform()];
  yield [idle(), new CompressionStream('gzip')];
  yield [pass(), transform()];
  yield [pass(), async function*(source) { yield* source; }, transform()];
  yield [busy(), sink()];
  yield [idle(), sink()];
  yield [busyWeb(), transform()];
  yield [transform(), pass()];
  yield [transform(), transform()];
  yield [transform(), sink()];
}

for (const error of [undefined, new Error('boom')]) {
  const check = common.mustCallAtLeast((actual) => {
    if (error) {
      assert.strictEqual(actual, error);
    } else {
      assert.strictEqual(actual.name, 'AbortError');
    }
  });

  for (const streams of compositions(check)) {
    const composed = compose(...streams)
      .on('end', common.mustNotCall())
      .on('error', common.mustCall(check))
      .on('close', common.mustCall());
    composed.read(0);
    setImmediate(() => composed.destroy(error));
  }
}

// The destination of an outer pipeline closes.
{
  const source = new Readable({ read() { this.push('x'); } });
  const destination = new Writable({ write() { this.destroy(); } });
  pipeline(
    source.compose(new TransformStream()),
    destination,
    common.mustCall((err) => {
      assert.strictEqual(err.code, 'ERR_STREAM_PREMATURE_CLOSE');
      assert.strictEqual(source.destroyed, true);
    }),
  );
}

// The signal of readable.compose() is aborted.
{
  const ac = new AbortController();
  const source = new Readable({ read() { this.push('x'); } });
  source.compose(new TransformStream(), { signal: ac.signal })
    .on('error', common.expectsError({ name: 'AbortError' }))
    .on('close', common.mustCall(() => {
      assert.strictEqual(source.destroyed, true);
    }));
  setImmediate(() => ac.abort());
}

// All of the data was read, this is not an abort.
{
  const source = Readable.from(['a', 'b']);
  const composed = source.compose(new TransformStream());
  composed.toArray().then(common.mustCall((chunks) => {
    assert.strictEqual(chunks.join(''), 'ab');
  }));
  composed.on('error', common.mustNotCall());
  composed.on('close', common.mustCall());
}

// The last stream has closed before, but the others are still in use.
for (const error of [undefined, new Error('boom')]) {
  const head = new PassThrough();
  const composed = compose(
    head,
    new Transform({
      transform(chunk, encoding, callback) {
        this.push(null);
        callback();
      },
    }),
    new PassThrough(),
  );
  head.on('error', common.mustCall());
  composed.on('error', common.mustCall((err) => {
    if (error) {
      assert.strictEqual(err, error);
    } else {
      assert.strictEqual(err.name, 'AbortError');
    }
  }));
  composed.on('close', common.mustCall(() => {
    assert.strictEqual(head.destroyed, true);
  }));
  composed.on('end', common.mustCall(() => {
    setImmediate(() => composed.destroy(error));
  }));
  composed.resume();
  composed.write('a');
}
