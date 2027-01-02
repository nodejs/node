'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const fixtures = require('../common/fixtures');
const assert = require('assert');
const http2 = require('http2');
const tls = require('tls');

// Reading from the socket must stay stopped while the inbound DATA queued on
// streams that the application does not read exceeds maxSessionMemory, even
// when the session keeps completing writes (here the PING acknowledgements
// that each batch of frames below makes it send).

const kBatches = 40;
const kFramesPerBatch = 1000;
const kTotalFrames = kBatches * kFramesPerBatch;
const kStreamIds = [1, 3, 5, 7];

function frame(type, flags, id, payload) {
  const header = Buffer.alloc(9);
  header.writeUIntBE(payload.length, 0, 3);
  header[3] = type;
  header[4] = flags;
  header.writeUInt32BE(id, 5);
  return Buffer.concat([header, payload]);
}

const streams = [];
const server = http2.createSecureServer({
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
  maxSessionMemory: 1,
});
let serverSession;
server.on('session', (session) => {
  serverSession = session;
  session.on('error', () => {});
});
server.on('stream', (stream) => {
  stream.on('error', () => {});
  streams.push(stream);
});

server.listen(0, common.mustCall(() => {
  const client = tls.connect({
    port: server.address().port,
    ALPNProtocols: ['h2'],
    rejectUnauthorized: false,
  });
  client.on('error', () => {});

  client.on('secureConnect', () => {
    client.write(Buffer.from('PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n'));
    client.write(frame(4, 0, 0, Buffer.alloc(0)));
  });

  let started = false;
  client.on('data', (chunk) => {
    if (started || chunk.length < 9 || chunk[3] !== 4) return;
    started = true;
    client.write(frame(4, 1, 0, Buffer.alloc(0)));
    const hpack = Buffer.from([0x83, 0x86, 0x84, 0x01, 0x01, 0x61]);
    for (const id of kStreamIds) client.write(frame(1, 4, id, hpack));
    const ping = frame(6, 0, 0, Buffer.alloc(8));
    const payload = Buffer.alloc(1, 0x61);
    let i = 0;
    const send = () => {
      const id = kStreamIds[i % kStreamIds.length];
      const parts = [ping];
      for (let j = 0; j < kFramesPerBatch; j++)
        parts.push(frame(0, 0, id, payload));
      client.write(Buffer.concat(parts));
      // Separate socket reads, each one making the session write a PING ACK.
      if (++i < kBatches) setTimeout(send, 2);
    };
    send();
  });

  // Wait until the amount of queued data stops growing.
  let last = -1;
  let stable = 0;
  const timer = setInterval(common.mustCallAtLeast(() => {
    const total = streams.reduce((n, s) => n + s.readableLength, 0);
    stable = total === last ? stable + 1 : 0;
    last = total;
    if (streams.length < kStreamIds.length || stable < 10) return;
    clearInterval(timer);
    client.destroy();
    server.close();
    serverSession.destroy();
    // Each queued 1-byte chunk is charged 129 bytes, so the limit of 1 MB is
    // reached after 7752 frames. Reading only stops after the current socket
    // read was processed, which can hold up to 64 KiB, or about 6550 more
    // frames of 10 bytes, plus the rest of a partially received TLS record of
    // up to 16 KiB. That is less than 16000 frames in total.
    assert.ok(total < kTotalFrames / 2,
              `session kept reading past maxSessionMemory: ${total} bytes`);
  }), 50);
}));
