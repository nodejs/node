'use strict';
const common = require('../common');

if (!common.hasCrypto)
  common.skip('missing crypto');

// Verify that a tls.Server destroys a connection whose handshake does
// not complete within handshakeTimeout, whether or not a
// 'tlsClientError' listener is attached.

const assert = require('assert');
const tls = require('tls');
const net = require('net');
const fixtures = require('../common/fixtures');

const options = {
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
  handshakeTimeout: common.platformTimeout(50),
};

function test(withListener, cb) {
  const server = tls.createServer(options, common.mustNotCall());

  if (withListener) {
    server.on('tlsClientError', common.mustCall((err, socket) => {
      assert.strictEqual(err.code, 'ERR_TLS_HANDSHAKE_TIMEOUT');
      assert.strictEqual(socket._secureEstablished, false);
    }));
  }

  server.listen(0, common.mustCall(() => {
    const client = net.connect(server.address().port);
    client.on('error', common.mustNotCall());
    client.on('close', common.mustCall(() => {
      server.close(cb);
    }));
  }));
}

test(true, common.mustCall(() => test(false, common.mustCall())));
