'use strict';

const common = require('../common');

if (!common.hasCrypto)
  common.skip('missing crypto');

const http2 = require('http2');
const net = require('net');
const {
  Frame,
  SettingsFrame,
  kClientMagic,
} = require('../common/http2');

// After session.goaway() sent a GOAWAY and no stream is open, nghttp2 no longer
// wants to read from the connection and discards what the peer sends, so a
// frame over the maximum frame size is not a protocol error anymore and
// 'error' must not be emitted. The session must still keep reading, so that it
// notices the peer closing the connection.
//
// Unlike test-http2-server-goaway-notice-peer-end.js, the peer sends an invalid
// frame after the GOAWAY. This documents that such a frame is ignored.

const server = http2.createServer();

server.on('session', common.mustCall((session) => {
  session.on('error', common.mustNotCall());
  session.once('remoteSettings', common.mustCall(() => {
    session.goaway(http2.constants.NGHTTP2_NO_ERROR, 0x7fffffff);
  }));
  session.on('close', common.mustCall(() => server.close()));
}));

server.listen(0, common.mustCall(() => {
  const conn = net.connect({
    port: server.address().port,
    allowHalfOpen: true,
  });

  conn.write(Buffer.concat([kClientMagic, new SettingsFrame().data]));

  let inbuf = Buffer.alloc(0);
  let sent = false;
  conn.on('data', (chunk) => {
    inbuf = Buffer.concat([inbuf, chunk]);
    while (inbuf.length >= 9) {
      const length = inbuf.readUIntBE(0, 3);
      if (inbuf.length < 9 + length) return;
      const type = inbuf[3];
      const flags = inbuf[4];
      inbuf = inbuf.subarray(9 + length);

      if (type === 0x04 && (flags & 0x01) === 0) {
        conn.write(new SettingsFrame(true).data);
      } else if (type === 0x07 && !sent) {
        // GOAWAY received: send a DATA frame header claiming a length of
        // 16385, over the default max_frame_size of 16384, then close the
        // connection.
        sent = true;
        conn.end(new Frame(16385, 0x00, 0, 1).data);
      }
    }
  });

  // The server must close the connection too.
  conn.on('end', common.mustCall(() => conn.end()));
  conn.on('close', common.mustCall());
}));
