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

// A request whose body is not fully read keeps its stream alive after both sides
// ended it, so nghttp2 already considers it closed. When the peer sends
// GOAWAY(NO_ERROR), the session starts a graceful close. If nghttp2 then
// terminates the session internally because of a protocol error (here, an
// oversized frame), the session must still be torn down and the error
// surfaced, rather than leaving the connection hanging.

const server = http2.createServer();

server.on('stream', common.mustCall((stream) => {
  // Read only part of the request body, then answer, leaving the rest of
  // the body buffered.
  stream.once('readable', common.mustCall(() => {
    stream.read(1);
    stream.respond({ ':status': 200 }, { endStream: true });
  }));
  stream.on('error', common.expectsError({
    code: 'ERR_HTTP2_ERROR',
    name: 'Error',
    message: 'Protocol error'
  }));
  stream.on('close', common.mustCall());
}));

server.on('session', common.mustCall((session) => {
  session.on('goaway', common.mustCall());
  session.on('error', common.expectsError({
    code: 'ERR_HTTP2_ERROR',
    name: 'Error',
    message: 'Protocol error'
  }));
  session.on('close', common.mustCall(() => server.close()));
}));

server.listen(0, common.mustCall(() => {
  const conn = net.connect({
    port: server.address().port,
    allowHalfOpen: true,
  });

  const body = Buffer.from('ABCD');
  const data = new Frame(body.length, 0x00, 0x01, 1).data; // END_STREAM
  conn.write(Buffer.concat([
    kClientMagic,
    new SettingsFrame().data,
    new HeadersFrame(1, kFakeRequestHeaders, 0, false).data,
    data,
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
        // The response has ended: send GOAWAY(NO_ERROR), then a DATA frame
        // header claiming a length of 16385, over the default
        // max_frame_size of 16384. The GOAWAY and the oversized frame header
        // are written together and must be received in the same read of the
        // socket: in a later read nghttp2 would already have stopped reading.
        sent = true;
        conn.write(Buffer.concat([
          new Frame(8, 0x07, 0, 0).data,
          Buffer.alloc(8),
          new Frame(16385, 0x00, 0, 1).data,
        ]));
      }
    }
  });

  // The server must close the connection after the terminating GOAWAY.
  conn.on('end', common.mustCall(() => conn.end()));
  conn.on('close', common.mustCall());
}));
