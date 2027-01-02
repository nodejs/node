'use strict';

// Refs: https://github.com/nodejs/node/issues/49484
// `socket.resetAndDestroy()` should work on a `tls.TLSSocket`.

const common = require('../common');

if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const fixtures = require('../common/fixtures');
const tls = require('tls');

const server = tls.createServer({
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
}, common.mustCall((socket) => {
  socket.on('error', common.mustCall((err) => {
    assert.strictEqual(err.code, 'ECONNRESET');
  }));
  socket.on('close', common.mustCall(() => server.close()));
  // The client waits for this, so that both sides have completed the handshake.
  socket.write('ready');
}));

server.listen(0, common.mustCall(() => {
  const client = tls.connect({
    port: server.address().port,
    rejectUnauthorized: false,
  });
  client.once('data', common.mustCall(() => client.resetAndDestroy()));
}));
