'use strict';

// The writable of Duplex.from() may finish or close while the duplex waits for
// its 'drain' or 'finish' event. The pending callback has to be called anyway.

const common = require('../common');
const assert = require('assert');
const net = require('net');
const {
  Duplex,
  PassThrough,
  Readable,
  Stream,
  Writable,
  finished,
  pipeline,
} = require('stream');

// It closes without an error and without 'finish' after it was ended.
{
  const writable = new Writable({
    write(chunk, encoding, callback) {
      setImmediate(() => {
        this.destroy();
        callback();
      });
    },
  });
  pipeline(Readable.from(['a']), Duplex.from({ writable }), common.mustSucceed());
}

// It is ended by somebody else while a write waits for 'drain'.
{
  const chunks = [];
  const writable = new Writable({
    highWaterMark: 1,
    write(chunk, encoding, callback) {
      chunks.push(`${chunk}`);
      setImmediate(callback);
    },
  });
  const duplex = Duplex.from({ writable });
  duplex.on('close', common.mustCall());
  duplex.write('a', common.mustSucceed(() => {
    assert.deepStrictEqual(chunks, ['a']);
    duplex.end(common.mustSucceed());
  }));
  writable.end();
}

// Data that it cannot take any more is an error.
{
  const writable = new Writable({
    highWaterMark: 1,
    write(chunk, encoding, callback) { setImmediate(callback); },
  });
  const duplex = Duplex.from({ writable });
  duplex.on('error', common.expectsError({ code: 'ERR_STREAM_PREMATURE_CLOSE' }));
  duplex.write('a', common.mustSucceed());
  duplex.write('b', common.expectsError({ code: 'ERR_STREAM_PREMATURE_CLOSE' }));
  writable.end();
}

// 'finish' is emitted by end().
{
  const writable = new Stream();
  writable.writable = true;
  writable.write = common.mustCall(() => true);
  writable.end = common.mustCall(() => {
    writable.writable = false;
    writable.emit('finish');
    writable.emit('close');
  });
  Duplex.from({ writable }).end('a', common.mustSucceed());
}

// destroy() reports its error, also if the writable closes without one.
{
  const error = new Error('boom');
  const writable = new Writable({ write() {} });
  const duplex = Duplex.from({ writable });
  duplex.on('error', common.mustCall((err) => assert.strictEqual(err, error)));
  writable.on('finish', common.mustCall(() => duplex.destroy(error)));
  writable.end();
}

// An error is still reported as an error.
{
  const error = new Error('boom');
  const writable = new Writable({
    highWaterMark: 1,
    write(chunk, encoding, callback) { setImmediate(callback, error); },
  });
  pipeline(Readable.from(['a']), Duplex.from({ writable }), common.mustCall((err) => {
    assert.strictEqual(err, error);
  }));
}

// A socket ends itself when the peer has ended the connection. What the peer
// has sent before can still be read.
{
  const size = 16 * 1024 * 1024;
  const server = net.createServer(common.mustCall((socket) => {
    const readable = socket.pipe(new PassThrough());
    const duplex = Duplex.from({ readable, writable: socket });
    // Larger than the buffers of the socket, the write waits for 'drain'.
    duplex.write(Buffer.alloc(size), common.mustSucceed(() => {
      duplex.end();
      duplex.setEncoding('utf8');
      duplex.on('data', common.mustCall((chunk) => {
        assert.strictEqual(chunk, 'request');
      }));
    }));
    finished(duplex, common.mustSucceed(() => server.close()));
  }));
  server.listen(0, common.mustCall(() => {
    const client = net.connect({ port: server.address().port, allowHalfOpen: true });
    let received = 0;
    client.end('request');
    setTimeout(() => {
      client.on('data', (chunk) => { received += chunk.length; });
    }, 100);
    client.on('end', common.mustCall(() => {
      assert.strictEqual(received, size);
    }));
  }));
}
