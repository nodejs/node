'use strict';

// Requests that wait for the peer to allow more concurrent streams are kept in
// the outbound queue of nghttp2. A long queue must not close the session.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const http2 = require('http2');

// More than the 5000 frames that nghttp2 allows in the queue by default, in
// addition to the 100 requests that are sent right away.
const kRequests = 5200;

const server = http2.createServer({ settings: { maxConcurrentStreams: 100 } });
server.on('stream', common.mustCall((stream) => {
  stream.respond({ ':status': 204 }, { endStream: true });
}, kRequests));

server.listen(0, common.mustCall(() => {
  const client = http2.connect(`http://localhost:${server.address().port}`);
  client.on('error', common.mustNotCall());

  let remaining = kRequests;
  const onClose = common.mustCall(() => {
    if (--remaining === 0) {
      client.close();
      server.close();
    }
  }, kRequests);

  for (let i = 0; i < kRequests; i++) {
    const req = client.request();
    req.on('error', common.mustNotCall());
    req.on('close', onClose);
    req.resume();
  }
}));
