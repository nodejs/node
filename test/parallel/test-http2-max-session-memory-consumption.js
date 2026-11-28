'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const http2 = require('http2');
const net = require('net');
const { Writable } = require('stream');
const test = require('node:test');

const kStreams = 2;
const kFramesPerStream = 800;
const kPayload = Buffer.alloc(1024, 0x61);
const kExpected = kStreams * kFramesPerStream * kPayload.length;
const kStreamWindow = kFramesPerStream * kPayload.length;

function frame(type, flags, id, payload) {
  const header = Buffer.alloc(9);
  header.writeUIntBE(payload.length, 0, 3);
  header[3] = type;
  header[4] = flags;
  header.writeUInt32BE(id, 5);
  return Buffer.concat([header, payload]);
}

function run(mode, callback) {
  const compat = mode.includes('compat');
  let received = 0;
  let completed = 0;
  let client;

  // The raw client below does not honor flow control, so give each stream a
  // window large enough for everything it sends.
  const options = {
    maxSessionMemory: 1,
    settings: { initialWindowSize: kStreamWindow },
  };
  const server = compat ?
    http2.createServer(options, attach) :
    http2.createServer(options);

  function finish() {
    if (++completed !== kStreams) return;

    assert.strictEqual(received, kExpected);
    client.destroy();
    server.close(callback);
  }

  function attach(readable) {
    readable.on('error', () => {});

    if (mode === 'core-encoding') {
      readable.setEncoding('utf8');
    }

    if (mode.startsWith('pipe')) {
      const sink = new Writable({
        highWaterMark: 1,
        write(chunk, encoding, done) {
          received += chunk.length;
          setImmediate(done);
        },
      });
      sink.on('finish', finish);
      readable.pipe(sink);
      return;
    }

    readable.on('readable', () => {
      let chunk;
      while ((chunk = readable.read()) !== null) {
        received += chunk.length;
      }
    });
    readable.on('end', finish);
  }

  if (!compat) {
    server.on('stream', attach);
  }
  server.on('session', (session) => {
    session.on('error', () => {});
    // Data delivered to a paused stream is credited back only when the stream
    // resumes, so the connection window has to fit everything as well, or
    // nghttp2 may answer with a FLOW_CONTROL_ERROR GOAWAY depending on timing.
    // Only raise it where the default is smaller than that.
    if (session.state.localWindowSize < kExpected) {
      session.setLocalWindowSize(kExpected);
    }
  });

  server.listen(0, common.mustCall(() => {
    client = net.connect(server.address().port, '127.0.0.1');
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
      const parts = [];
      for (let i = 0; i < kStreams; i++) {
        parts.push(frame(1, 4, 1 + i * 2, hpack));
      }
      for (let i = 0; i < kFramesPerStream; i++) {
        const flags = i === kFramesPerStream - 1 ? 1 : 0;
        for (let j = 0; j < kStreams; j++) {
          parts.push(frame(0, flags, 1 + j * 2, kPayload));
        }
      }
      client.write(Buffer.concat(parts));
    });
  }));
}

for (const mode of [
  'core',
  'compat',
  'pipe-core',
  'pipe-compat',
  'core-encoding',
]) {
  test(mode, (_, done) => run(mode, done));
}
