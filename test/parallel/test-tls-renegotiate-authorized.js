'use strict';

// `authorized` describes the client certificate of a connection's most recent
// handshake. A client whose certificate verified must not keep
// `authorized: true` after a renegotiation in which it fails verification.

const common = require('../common');

if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('node:assert');
const { once } = require('node:events');
const tls = require('node:tls');
const fixtures = require('../common/fixtures');

const key = fixtures.readKey('agent2-key.pem');
const cert = fixtures.readKey('agent2-cert.pem');

// The client's certificate, agent1, is issued by ca1. Node's client can't
// change its certificate mid-connection, so the server changes which CA it
// trusts between handshakes instead.
const trusting = { key, cert, ca: fixtures.readKey('ca1-cert.pem') };
const distrusting = { key, cert, ca: fixtures.readKey('ca2-cert.pem') };

const server = tls.createServer({
  ...trusting,
  requestCert: true,
  // The application checks `authorized` itself.
  rejectUnauthorized: false,
  // TLS 1.3 has no renegotiation.
  maxVersion: 'TLSv1.2',
});

server.listen(0, common.mustCall(async () => {
  const client = tls.connect({
    port: server.address().port,
    key: fixtures.readKey('agent1-key.pem'),
    cert: fixtures.readKey('agent1-cert.pem'),
    rejectUnauthorized: false,
  });
  const [socket] = await once(server, 'secureConnection');
  await once(client, 'secureConnect');

  const renegotiate = () => Promise.all([
    once(socket, 'secure'),
    new Promise((resolve) => {
      client.renegotiate({}, common.mustSucceed(resolve));
    }),
  ]);

  assert.strictEqual(socket.authorized, true);
  assert.strictEqual(socket.authorizationError, null);

  socket.setKeyCert(distrusting);
  await renegotiate();
  assert.strictEqual(socket.authorized, false);
  assert.strictEqual(socket.authorizationError,
                     'UNABLE_TO_VERIFY_LEAF_SIGNATURE');

  socket.setKeyCert(trusting);
  await renegotiate();
  assert.strictEqual(socket.authorized, true);
  assert.strictEqual(socket.authorizationError, null);

  client.destroy();
  server.close();
}));
