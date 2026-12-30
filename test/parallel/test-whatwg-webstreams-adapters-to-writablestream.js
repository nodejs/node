// Flags: --no-warnings --expose-internals

'use strict';

const common = require('../common');

const assert = require('assert');

const {
  newWritableStreamFromStreamWritable,
} = require('internal/webstreams/adapters');

const {
  Duplex,
  Transform,
  Writable,
  PassThrough,
} = require('stream');

class TestWritable extends Writable {
  constructor(asyncWrite = false) {
    super();
    this.chunks = [];
    this.asyncWrite = asyncWrite;
  }

  _write(chunk, encoding, callback) {
    this.chunks.push({ chunk, encoding });
    if (this.asyncWrite) {
      setImmediate(() => callback());
      return;
    }
    callback();
  }
}

[1, {}, false, []].forEach((arg) => {
  assert.throws(() => newWritableStreamFromStreamWritable(arg), {
    code: 'ERR_INVALID_ARG_TYPE',
  });
});

{
  // Closing the WritableStream normally closes the stream.Writable
  // without errors.

  const writable = new TestWritable();
  writable.on('error', common.mustNotCall());
  writable.on('finish', common.mustCall());
  writable.on('close', common.mustCall());

  const writableStream = newWritableStreamFromStreamWritable(writable);

  writableStream.close().then(common.mustCall(() => {
    assert(writable.destroyed);
  }));
}

{
  // Aborting the WritableStream errors the stream.Writable

  const error = new Error('boom');
  const writable = new TestWritable();
  writable.on('error', common.mustCall((reason) => {
    assert.strictEqual(reason, error);
  }));
  writable.on('finish', common.mustNotCall());
  writable.on('close', common.mustCall());

  const writableStream = newWritableStreamFromStreamWritable(writable);

  writableStream.abort(error).then(common.mustCall(() => {
    assert(writable.destroyed);
  }));
}

{
  // Destroying the stream.Writable prematurely errors the
  // WritableStream

  const error = new Error('boom');
  const writable = new TestWritable();

  const writableStream = newWritableStreamFromStreamWritable(writable);
  assert.rejects(writableStream.close(), error).then(common.mustCall());
  writable.destroy(error);
}

{
  // Ending the stream.Writable directly errors the WritableStream
  const writable = new TestWritable();

  const writableStream = newWritableStreamFromStreamWritable(writable);

  assert.rejects(writableStream.close(), {
    code: 'ABORT_ERR'
  }).then(common.mustCall());

  writable.end();
}

{
  const writable = new TestWritable();
  const writableStream = newWritableStreamFromStreamWritable(writable);
  const writer = writableStream.getWriter();
  const ec = new TextEncoder();
  writer.write(ec.encode('hello')).then(common.mustCall(() => {
    assert.strictEqual(writable.chunks.length, 1);
    assert.deepStrictEqual(
      writable.chunks[0],
      {
        chunk: Buffer.from('hello'),
        encoding: 'buffer'
      });
  }));
}

{
  const writable = new TestWritable(true);

  writable.on('error', common.mustNotCall());
  writable.on('close', common.mustCall());
  writable.on('finish', common.mustCall());

  const writableStream = newWritableStreamFromStreamWritable(writable);
  const writer = writableStream.getWriter();
  const ec = new TextEncoder();
  writer.write(ec.encode('hello')).then(common.mustCall(() => {
    assert.strictEqual(writable.chunks.length, 1);
    assert.deepStrictEqual(
      writable.chunks[0],
      {
        chunk: Buffer.from('hello'),
        encoding: 'buffer'
      });
    writer.close().then(common.mustCall());
  }));
}

{
  const duplex = new PassThrough();
  duplex.setEncoding('utf8');
  const writableStream = newWritableStreamFromStreamWritable(duplex);
  const ec = new TextEncoder();
  writableStream
    .getWriter()
    .write(ec.encode('hello'))
    .then(common.mustCall());

  duplex.on('data', common.mustCall((chunk) => {
    assert.strictEqual(chunk, 'hello');
  }));
}

{
  const writable = new Writable();
  writable.destroy();
  const writableStream = newWritableStreamFromStreamWritable(writable);
  const writer = writableStream.getWriter();
  writer.closed.then(common.mustCall());
}

{
  const duplex = new Duplex({ writable: false });
  const writableStream = newWritableStreamFromStreamWritable(duplex);
  const writer = writableStream.getWriter();
  writer.closed.then(common.mustCall());
}

{
  const duplex = new PassThrough();
  const writableStream = newWritableStreamFromStreamWritable(duplex);
  const ec = new TextEncoder();
  const arrayBuffer = ec.encode('hello').buffer;
  writableStream
    .getWriter()
    .write(arrayBuffer)
    .then(common.mustCall());

  duplex.on('data', common.mustCall((chunk) => {
    assert(chunk instanceof Buffer);
    assert(chunk.equals(Buffer.from('hello')));
  }));
}

{
  const duplex = new PassThrough({ objectMode: true });
  const writableStream = newWritableStreamFromStreamWritable(duplex);
  const ec = new TextEncoder();
  const arrayBuffer = ec.encode('hello').buffer;
  writableStream
    .getWriter()
    .write(arrayBuffer)
    .then(common.mustCall());

  duplex.on('data', common.mustCall((chunk) => {
    assert(chunk instanceof ArrayBuffer);
    assert.strictEqual(chunk, arrayBuffer);
  }));
}

{
  // Test that the stream doesn't hang when the underlying Writable
  // emits 'drain' synchronously during write().
  // Fixes: https://github.com/nodejs/node/issues/61145
  const writable = new Writable({
    write(chunk, encoding, callback) {
      callback();
    },
  });

  // Force synchronous 'drain' emission during write()
  // to simulate a stream that doesn't have Node.js's built-in kSync protection.
  writable.write = function(chunk) {
    this.emit('drain');
    return false;
  };

  const writableStream = newWritableStreamFromStreamWritable(writable);
  const writer = writableStream.getWriter();
  writer.write(new Uint8Array([1, 2, 3])).then(common.mustCall());
  writer.write(new Uint8Array([4, 5, 6])).then(common.mustCall());
}

{
  // Test that chunks are not dropped and backpressure is still applied when
  // writableNeedDrain is already true before writing through the adapter.
  const chunks = [];
  let drained = false;
  const writable = new Writable({
    highWaterMark: 1,
    write(chunk, encoding, callback) {
      chunks.push(chunk.toString());
      setImmediate(callback);
    },
  });

  writable.on('drain', () => {
    drained = true;
  });

  assert.strictEqual(writable.write('a'), false);
  assert.strictEqual(writable.writableNeedDrain, true);

  const writer = Writable.toWeb(writable).getWriter();
  writer.write('b').then(() => {
    assert.strictEqual(drained, true);
    assert.strictEqual(writable.writableNeedDrain, false);
    return Promise.all([
      writer.write('c'),
      writer.close(),
    ]);
  }).then(common.mustCall(() => {
    assert.deepStrictEqual(chunks, ['a', 'b', 'c']);
  }));
}

{
  // Closing a WritableStream adapted from a Duplex should not wait for the
  // readable side to end.
  const duplex = new Duplex({
    write(chunk, encoding, callback) {
      setImmediate(callback);
    },
    final(callback) {
      setImmediate(callback);
    },
    read() {},
  });

  const writer = Writable.toWeb(duplex).getWriter();
  writer.write(Buffer.from('hello'));
  writer.close().then(common.mustCall(() => {
    assert.strictEqual(duplex.writableFinished, true);
    assert.strictEqual(duplex.readableEnded, false);
  }));
}

{
  // Premature destroy() before 'finish' on a Duplex should still reject
  // writer.close().
  const duplex = new Duplex({
    write(chunk, encoding, callback) {},
    read() {},
  });

  const writer = Writable.toWeb(duplex).getWriter();
  writer.write(Buffer.from('hello')).catch(() => {});
  assert.rejects(writer.close(), { code: 'ABORT_ERR' }).then(common.mustCall());
  duplex.destroy();
}

{
  // Errors before 'finish' on a Duplex should still reject writer.close().
  const error = new Error('boom');
  const duplex = new Duplex({
    write(chunk, encoding, callback) {
      setImmediate(() => callback(error));
    },
    read() {},
  });

  const writer = Writable.toWeb(duplex).getWriter();
  writer.write(Buffer.from('hello')).catch(() => {});
  assert.rejects(writer.close(), error).then(common.mustCall());
}

{
  // Errors in Transform._flush() happen before 'finish' and should reject
  // writer.close().
  const error = new Error('flush boom');
  const transform = new Transform({
    transform(chunk, encoding, callback) {
      callback(null, chunk);
    },
    flush(callback) {
      setImmediate(() => callback(error));
    },
  });

  const writer = Writable.toWeb(transform).getWriter();
  writer.write(Buffer.from('hello'));
  assert.rejects(writer.close(), error).then(common.mustCall());
}

{
  // Standalone Writable.toWeb(duplex) should not emit an unhandled 'error'
  // if the Duplex errors after writer.close() has already resolved.
  const duplex = new Duplex({
    write(chunk, encoding, callback) { callback(); },
    read() {},
  });

  const writer = Writable.toWeb(duplex).getWriter();
  writer.write(Buffer.from('hello'));
  writer.close().then(common.mustCall(() => {
    duplex.destroy(new Error('late error'));
  }));
}

{
  // Pure Writable streams should still wait for 'close' and surface _destroy()
  // errors on writer.close().
  const error = new Error('destroy boom');
  const writable = new Writable({
    write(chunk, encoding, callback) { callback(); },
    destroy(err, callback) {
      setImmediate(() => callback(err || error));
    },
  });

  const writer = Writable.toWeb(writable).getWriter();
  writer.write(Buffer.from('hello'));
  assert.rejects(writer.close(), error).then(common.mustCall());
}
