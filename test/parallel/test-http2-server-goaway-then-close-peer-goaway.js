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

// A GOAWAY queued by session.goaway() followed by session.close(), and a
// GOAWAY(NO_ERROR) from the peer, are not an internal termination by nghttp2:
// the session must close gracefully without emitting 'error'.

const server = http2.createServer();

server.on('session', common.mustCall((session) => {
  session.on('error', common.mustNotCall());
  session.once('remoteSettings', common.mustCall(() => {
    session.goaway(http2.constants.NGHTTP2_NO_ERROR, 0);
    session.close();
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
        // Answer the GOAWAY with a GOAWAY(NO_ERROR) of our own.
        sent = true;
        conn.write(Buffer.concat([
          new Frame(8, 0x07, 0, 0).data,
          Buffer.alloc(8),
        ]));
      }
    }
  });

  conn.on('end', common.mustCall(() => conn.end()));
  conn.on('close', common.mustCall());
}));
