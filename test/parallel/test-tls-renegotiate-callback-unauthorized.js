'use strict';

// If a renegotiation is done to request a client certificate, and the client is
// rejected because of it, then the callback has to be called with an error.

const common = require('../common');

if (!common.hasCrypto)
  common.skip('missing crypto');

if (require('../common/crypto').isBoringSSL)
  common.skip('BoringSSL does not support caller-initiated renegotiation');

const assert = require('node:assert');
const {
  SSL_OP_NO_SESSION_RESUMPTION_ON_RENEGOTIATION,
} = require('node:crypto').constants;
const tls = require('node:tls');
const fixtures = require('../common/fixtures');

// The server trusts ca2: it issued agent3, while agent2 signed itself.
for (const [name, authorized] of [['agent3', true], ['agent2', false]]) {
  const server = tls.createServer({
    key: fixtures.readKey('agent10-key.pem'),
    cert: fixtures.readKey('agent10-cert.pem'),
    ca: fixtures.readKey('ca2-cert.pem'),
    maxVersion: 'TLSv1.2',
    allowRenegotiation: true,
    // The certificate is not requested if the client resumes its session.
    secureOptions: SSL_OP_NO_SESSION_RESUMPTION_ON_RENEGOTIATION,
  }, common.mustCall((socket) => {
    socket.on('error', () => {}).resume();
    socket.renegotiate({
      requestCert: true,
      rejectUnauthorized: true,
    }, common.mustCall((err) => {
      assert.strictEqual(err?.code, authorized ? undefined : 'ERR_SOCKET_CLOSED');
      assert.strictEqual(socket.authorized, authorized);
      assert.strictEqual(socket.destroyed, !authorized);
      socket.destroy();
      server.close();
    }));
  }));

  server.listen(0, common.mustCall(() => {
    tls.connect({
      port: server.address().port,
      key: fixtures.readKey(`${name}-key.pem`),
      cert: fixtures.readKey(`${name}-cert.pem`),
      rejectUnauthorized: false,
      allowRenegotiation: true,
    }).on('error', () => {}).resume();
  }));
}
