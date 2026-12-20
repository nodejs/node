// Flags: --expose-gc
'use strict';

const common = require('../common');

if (!common.hasCrypto)
  common.skip('missing crypto');

const http2 = require('http2');
const net = require('net');
const {
  Frame,
  HeadersFrame,
  SettingsFrame,
  kClientMagic,
  kFakeRequestHeaders,
} = require('../common/http2');
const { gcUntil } = require('../common/gc');

// A request whose body is not fully read keeps its stream alive after both
// sides ended it. Once the response is complete and the peer sent
// GOAWAY(NO_ERROR) and closed the connection, the session must be closed and
// must not be kept alive by the stream. If the application drops every
// reference to the stream without reading it, both the session and the stream
// must be garbage collected.

let collected = 0;
const registry = new FinalizationRegistry(common.mustCall(() => {
  collected++;
}, 2));

const server = http2.createServer();

server.on('stream', common.mustCall(function(stream) {
  registry.register(stream, 'stream');
  // Read only part of the request body, then answer, leaving the rest of
  // the body buffered.
  stream.once('readable', common.mustCall(function() {
    this.read(1);
    this.respond({ ':status': 200 }, { endStream: true });
  }));
}));

server.on('session', common.mustCall((session) => {
  registry.register(session, 'session');
  session.on('close', common.mustCall(() => server.close()));
}));

server.listen(0, common.mustCall(() => {
  const conn = net.connect({
    port: server.address().port,
    allowHalfOpen: true,
  });

  const body = Buffer.from('ABCD');
  conn.write(Buffer.concat([
    kClientMagic,
    new SettingsFrame().data,
    new HeadersFrame(1, kFakeRequestHeaders, 0, false).data,
    new Frame(body.length, 0x00, 0x01, 1).data, // DATA, END_STREAM
    body,
  ]));

  let inbuf = Buffer.alloc(0);
  let sent = false;
  conn.on('data', (chunk) => {
    inbuf = Buffer.concat([inbuf, chunk]);
    while (inbuf.length >= 9) {
      const length = inbuf.readUIntBE(0, 3);
      if (inbuf.length < 9 + length) return;
      const type = inbuf[3];
      const flags = inbuf[4];
      const id = inbuf.readUInt32BE(5);
      inbuf = inbuf.subarray(9 + length);

      if (type === 0x04 && (flags & 0x01) === 0) {
        conn.write(new SettingsFrame(true).data);
      } else if (type === 0x01 && id === 1 && (flags & 0x01) && !sent) {
        // The response has ended: send GOAWAY(NO_ERROR) and close the
        // connection.
        sent = true;
        conn.end(Buffer.concat([
          new Frame(8, 0x07, 0, 0).data,
          Buffer.alloc(8),
        ]));
      }
    }
  });

  conn.on('end', common.mustCall(() => conn.end()));
  conn.on('close', common.mustCall(async () => {
    await gcUntil('session and stream collected', () => collected === 2, 100);
  }));
}));
