'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const http2 = require('http2');
const net = require('net');
const test = require('node:test');

// Inbound DATA that sits in the readable buffer of a stream, or of the
// compatibility request, that is in reading mode but is not consumed (a
// 'readable' listener that never calls read()) must count against
// maxSessionMemory like data on a paused stream.

const kStreams = 4;
const kFramesPerStream = 20000;
const kTotalFrames = kStreams * kFramesPerStream;

function frame(type, flags, id, payload) {
  const header = Buffer.alloc(9);
  header.writeUIntBE(payload.length, 0, 3);
  header[3] = type;
  header[4] = flags;
  header.writeUInt32BE(id, 5);
  return Buffer.concat([header, payload]);
}

function run(compat, encoding, callback) {
  const readables = [];
  const options = { maxSessionMemory: 1 };
  const server = compat ?
    http2.createServer(options, (req) => {
      req.on('error', () => {});
      if (encoding !== undefined) {
        req.setEncoding(encoding);
      }
      req.once('readable', () => {});
      readables.push(req);
    }) :
    http2.createServer(options);
  let serverSession;
  server.on('session', (session) => {
    serverSession = session;
    session.on('error', () => {});
  });
  if (!compat) {
    server.on('stream', (stream) => {
      stream.on('error', () => {});
      if (encoding !== undefined) {
        stream.setEncoding(encoding);
      }
      stream.once('readable', () => {});
      readables.push(stream);
    });
  }

  server.listen(0, common.mustCall(() => {
    const client = net.connect(server.address().port, '127.0.0.1');
    client.on('error', () => {});

    client.on('connect', () => {
      client.write(Buffer.from('PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n'));
      client.write(frame(4, 0, 0, Buffer.alloc(0)));
    });

    let started = false;
    client.on('data', (chunk) => {
      if (started || chunk.length < 9 || chunk[3] !== 4) return;
      started = true;
      client.write(frame(4, 1, 0, Buffer.alloc(0)));
      const hpack = Buffer.from([0x83, 0x86, 0x84, 0x01, 0x01, 0x61]);
      const payload = Buffer.alloc(1, 0x61);
      const parts = [];
      for (let s = 0; s < kStreams; s++) {
        const id = 1 + s * 2;
        parts.push(frame(1, 4, id, hpack));
      }
      for (let i = 0; i < kFramesPerStream; i++) {
        for (let s = 0; s < kStreams; s++) {
          parts.push(frame(0, 0, 1 + s * 2, payload));
        }
      }
      client.write(Buffer.concat(parts));
    });

    // Wait until the amount of queued data stops growing.
    let last = -1;
    let stable = 0;
    const timer = setInterval(common.mustCallAtLeast(() => {
      const total = readables.reduce((n, r) => n + r.readableLength, 0);
      stable = total === last ? stable + 1 : 0;
      last = total;
      if (readables.length < kStreams || stable < 10) return;
      clearInterval(timer);
      client.destroy();
      server.close();
      serverSession.destroy();
      assert.ok(total < kTotalFrames / 4,
                `session kept reading past maxSessionMemory: ${total} bytes`);
      callback();
    }), 50);
  }));
}

for (const [compat, encoding] of [
  [false, undefined],
  [true, undefined],
  [true, 'utf-8'],
]) {
  test(JSON.stringify({ compat, encoding }), (_, done) => run(compat, encoding, done));
}
