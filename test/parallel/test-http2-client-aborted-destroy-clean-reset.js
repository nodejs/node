'use strict';

// Verifies that a client stream destroyed from an 'aborted' listener while the
// peer sends a clean RST_STREAM does not throw while the stream is closing.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const http2 = require('node:http2');

const { NGHTTP2_CANCEL, NGHTTP2_NO_ERROR } = http2.constants;

const codes = [NGHTTP2_NO_ERROR, NGHTTP2_CANCEL];

const server = http2.createServer();

let next = 0;
server.on('stream', common.mustCall((stream) => {
  stream.on('error', common.mustNotCall());
  stream.close(codes[next++]);
}, codes.length));

let pending = codes.length;

server.listen(0, common.mustCall(() => {
  const client = http2.connect(`http://localhost:${server.address().port}`);

  for (let i = 0; i < codes.length; i++) {
    const req = client.request({ ':method': 'POST' });
    req.on('error', common.mustNotCall());
    req.on('aborted', common.mustCall(() => req.destroy()));
    req.on('close', common.mustCall(() => {
      if (--pending === 0) {
        client.close();
        server.close();
      }
    }));
    req.write('a');
  }
}));
