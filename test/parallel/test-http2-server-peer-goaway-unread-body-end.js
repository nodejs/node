'use strict';

const common = require('../common');

if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const http2 = require('http2');
const net = require('net');
const {
  Frame,
  HeadersFrame,
  SettingsFrame,
  kClientMagic,
  kFakeRequestHeaders,
} = require('../common/http2');

// A request whose body is not fully read keeps its stream alive after both
// sides ended it, so nghttp2 already considers it closed. Once the response is
// complete and the peer sent GOAWAY(NO_ERROR), the session is in a graceful
// close and nghttp2 no longer wants to read. The session must still notice
// that the peer closed the connection, and release the socket, instead of
// keeping it open for as long as the application holds the stream. The data of
// the stream that was not read yet must stay available to the application.

const server = http2.createServer();

let stream;
let received = '';

server.on('connection', common.mustCall((socket) => {
  socket.on('close', common.mustCall(() => {
    // The rest of the body that was already received must still be readable
    // after the socket is gone.
    setImmediate(() => stream.on('data', (chunk) => received += chunk));
  }));
}));

server.on('stream', common.mustCall((s) => {
  stream = s;
  // Read only part of the request body, then answer, leaving the rest of
  // the body buffered.
  stream.once('readable', common.mustCall(() => {
    stream.read(1);
    stream.respond({ ':status': 200 }, { endStream: true });
  }));
  stream.on('close', common.mustCall(() => {
    assert.strictEqual(received, 'BCD');
  }));
}));

server.on('session', common.mustCall((session) => {
  session.on('goaway', common.mustCall());
  session.on('error', common.mustNotCall());
  session.on('close', common.mustCall(() => {
    // The session is closed as soon as the socket is, even if the
    // application still holds the stream.
    assert.strictEqual(stream.destroyed, false);
    // The stream still points to its session.
    assert.strictEqual(stream.session.destroyed, true);
    assert.strictEqual(stream.session.socket, undefined);
    server.close();
  }));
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
        // connection. The GOAWAY and the FIN may arrive in the same read.
        sent = true;
        conn.end(Buffer.concat([
          new Frame(8, 0x07, 0, 0).data,
          Buffer.alloc(8),
        ]));
      }
    }
  });

  conn.on('end', common.mustCall(() => conn.end()));
  conn.on('close', common.mustCall());
}));
