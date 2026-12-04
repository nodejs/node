'use strict';

const common = require('../common');

if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const http2 = require('http2');

const server = http2.createServer();

server.listen(0, common.mustCall(() => {
  server.on('close', common.mustCall());
  server[Symbol.asyncDispose]().then(common.mustCall());
}));

// Disposing the server should close an idle session without client.close().
const serverWithSession = http2.createServer();
serverWithSession.listen(0, common.mustCall(() => {
  const client = http2.connect(`http://localhost:${serverWithSession.address().port}`);
  client.once('goaway', common.mustCall());
  client.once('remoteSettings', common.mustCall(() => {
    let serverClosed = false;
    serverWithSession.once('close', () => { serverClosed = true; });
    serverWithSession[Symbol.asyncDispose]().then(common.mustCall(() => {
      assert.ok(serverClosed, 'asyncDispose resolved before the server closed');
    }));
  }));
}));
