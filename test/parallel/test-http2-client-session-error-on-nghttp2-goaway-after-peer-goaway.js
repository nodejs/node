'use strict';

const common = require('../common');

if (!common.hasCrypto)
  common.skip('missing crypto');

const http2 = require('http2');
const net = require('net');
const {
  Frame,
  SettingsFrame,
} = require('../common/http2');

// When the server sends GOAWAY(NO_ERROR), the client session starts a graceful
// close on its own. If nghttp2 then terminates the session internally because
// of a protocol error from the server (here, an oversized frame), the error
// must still be surfaced on the client session.

const server = net.createServer({ allowHalfOpen: true }, common.mustCall((socket) => {
  // Skip the client connection preface, then wait for the HEADERS of the
  // first request before answering.
  let inbuf = Buffer.alloc(0);
  let prefaceSkipped = false;
  let answered = false;
  socket.on('data', (chunk) => {
    inbuf = Buffer.concat([inbuf, chunk]);
    if (!prefaceSkipped) {
      if (inbuf.length < 24) return;
      inbuf = inbuf.subarray(24);
      prefaceSkipped = true;
    }
    while (inbuf.length >= 9) {
      const length = inbuf.readUIntBE(0, 3);
      if (inbuf.length < 9 + length) return;
      const type = inbuf[3];
      inbuf = inbuf.subarray(9 + length);

      if (type === 0x01 && !answered) {
        answered = true;
        // GOAWAY(NO_ERROR), last stream id 0, then a DATA frame header
        // claiming a length of 16385, over the default max_frame_size. The
        // GOAWAY and the oversized frame header are written together and must
        // be received in the same read of the socket: in a later read nghttp2
        // would already have stopped reading.
        const goaway = new Frame(8, 0x07, 0, 0).data;
        socket.write(Buffer.concat([
          new SettingsFrame().data,
          goaway,
          Buffer.alloc(8),
          new Frame(16385, 0x00, 0, 1).data,
        ]));
      }
    }
  });
  socket.on('end', common.mustCall(() => socket.end()));
}));

server.listen(0, common.mustCall(() => {
  const client = http2.connect(`http://localhost:${server.address().port}`);

  client.on('goaway', common.mustCall());
  client.on('error', common.expectsError({
    code: 'ERR_HTTP2_ERROR',
    name: 'Error',
    message: 'Protocol error'
  }));
  client.on('close', common.mustCall(() => server.close()));

  const req = client.request({ ':path': '/' });
  req.on('error', common.expectsError({
    code: 'ERR_HTTP2_STREAM_ERROR',
  }));
  req.on('close', common.mustCall());
}));
