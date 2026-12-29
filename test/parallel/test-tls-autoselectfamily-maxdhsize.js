'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

if (require('../common/crypto').isBoringSSL)
  common.skip('BoringSSL does not support finite field DHE');

const assert = require('node:assert');
const { connect, createServer } = require('node:tls');
const { createMockedLookup } = require('../common/dns');
const fixtures = require('../common/fixtures');

// Without IPv6, fall back from another IPv4 loopback address instead.
const firstAddress = common.hasIPv6 ? '::1' : '127.0.0.2';

const server = createServer({
  key: fixtures.readKey('agent2-key.pem'),
  cert: fixtures.readKey('agent2-cert.pem'),
  dhparam: 'auto',
  ciphers: 'DHE-RSA-AES128-GCM-SHA256',
}, (peer) => {
  peer.on('error', () => {});
  peer.end();
});

// Each connection with autoSelectFamily falls back once from firstAddress.
const onAttemptFailed = common.mustCall((address) => {
  assert.strictEqual(address, firstAddress);
}, 3);

function attempt(autoSelectFamily, options) {
  return new Promise((resolve, reject) => {
    // The server only listens on IPv4. Falling back from the first address
    // replaces the client's TCP handle, which must preserve the DH size limit.
    const lookup = autoSelectFamily ?
      createMockedLookup(firstAddress, '127.0.0.1') :
      createMockedLookup('127.0.0.1');
    const socket = connect({
      host: 'agent2.example',
      port: server.address().port,
      rejectUnauthorized: false,
      maxVersion: 'TLSv1.2',
      autoSelectFamily,
      lookup,
      ...options,
    }, () => resolve(socket.getEphemeralKeyInfo()));
    socket.on('error', reject);
    if (autoSelectFamily) {
      socket.on('connectionAttemptFailed', onAttemptFailed);
    }
    socket.resume();
  });
}

server.listen(0, '127.0.0.1', common.mustCall(async () => {
  for (const autoSelectFamily of [false, true]) {
    const { type, size } = await attempt(autoSelectFamily, {});
    assert.strictEqual(type, 'DH');

    const exact = await attempt(autoSelectFamily, { maxDHSize: size });
    assert.strictEqual(exact.size, size);

    await assert.rejects(attempt(autoSelectFamily, { maxDHSize: size - 1 }), {
      code: 'ERR_TLS_DH_PARAM_SIZE',
      message: `DH parameter size ${size} is greater than ${size - 1}`,
    });
  }
  server.close();
}));
