'use strict';

const common = require('../common');

if (!common.hasCrypto) {
  common.skip('missing crypto');
}

const http2 = require('http2');

// Sessions with open streams are destroyed when the timeout expires.
const server = http2.createServer();

server.on('stream', common.mustCall((stream) => {
  // Never send a response.
  stream.on('close', common.mustCall());
  server.close({ timeout: common.platformTimeout(100) }, common.mustSucceed());
}));

server.listen(0, common.mustCall(() => {
  const client = http2.connect(`http://localhost:${server.address().port}`);
  client.on('error', () => {});
  client.on('close', common.mustCall());

  const req = client.request();
  req.on('response', common.mustNotCall());
  req.on('error', () => {});
  req.on('close', common.mustCall());
  req.end();
}));
