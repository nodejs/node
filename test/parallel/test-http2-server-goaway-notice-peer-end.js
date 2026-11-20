'use strict';

const common = require('../common');

if (!common.hasCrypto)
  common.skip('missing crypto');

const http2 = require('http2');
const net = require('net');
const {
  SettingsFrame,
  kClientMagic,
} = require('../common/http2');

// After session.goaway() is used to send a GOAWAY notice while no stream is
// open, nghttp2 no longer wants to read from the connection. The session must
// still notice that the peer closed the connection and clean up, instead of
// keeping the session and the socket open until the application closes it.

const server = http2.createServer();

server.on('session', common.mustCall((session) => {
  session.on('error', common.mustNotCall());
  session.once('remoteSettings', common.mustCall(() => {
    session.goaway(http2.constants.NGHTTP2_NO_ERROR, 0);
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
      } else if (type === 0x07) {
        // GOAWAY notice received: close our side of the connection.
        conn.end();
      }
    }
  });

  conn.on('close', common.mustCall());
}));
