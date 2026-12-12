'use strict';

// Verifies that a server stream destroyed from an 'aborted' listener while the
// peer sends a clean RST_STREAM does not throw while the stream is closing.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const http2 = require('node:http2');

const { NGHTTP2_CANCEL, NGHTTP2_NO_ERROR } = http2.constants;

const codes = [NGHTTP2_NO_ERROR, NGHTTP2_CANCEL];

const server = http2.createServer();

server.on('stream', common.mustCall((stream) => {
  stream.on('error', common.mustNotCall());
  stream.on('aborted', common.mustCall(() => stream.destroy()));
  stream.on('close', common.mustCall(() => {
    if (--pending === 0) {
      client.close();
      server.close();
    }
  }));
}, codes.length));

let pending = codes.length;
let client;

server.listen(0, common.mustCall(() => {
  client = http2.connect(`http://localhost:${server.address().port}`);

  for (const code of codes) {
    const req = client.request({ ':method': 'POST' });
    req.on('error', common.mustNotCall());
    req.on('close', common.mustCall());
    req.write('a', common.mustCall(() => req.close(code)));
  }
}));
