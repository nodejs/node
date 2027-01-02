'use strict';
const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const { hasOpenSSL, hasFIPS, isBoringSSL } = require('../common/crypto');
if (!hasOpenSSL(3, 5) || isBoringSSL)
  common.skip('requires OpenSSL 3.5 or later');
if (hasFIPS())
  common.skip('hybrid and X25519 groups are not available in FIPS mode');

// Checks the group negotiated with the default group list, which 'auto' also
// selects, and with OpenSSL's DEFAULT keyword. A leading '*' marks the groups
// a client sends key shares for.

const assert = require('assert');
const fixtures = require('../common/fixtures');
const tls = require('tls');

const key = fixtures.readKey('agent2-key.pem');
const cert = fixtures.readKey('agent2-cert.pem');

const tests = [
  // Default client and server.
  [{}, {}, 'X25519MLKEM768'],
  [{ ecdhCurve: 'auto' }, { ecdhCurve: 'auto' }, 'X25519MLKEM768'],
  // The server prefers P-384 among the classical groups, without a retry for
  // clients that only sent an X25519 key share.
  [{}, { ecdhCurve: '*secp384r1:X25519' }, 'secp384r1'],
  [{ ecdhCurve: 'auto' }, { ecdhCurve: '*secp384r1:X25519' }, 'secp384r1'],
  [{}, { ecdhCurve: '*X25519:secp384r1' }, 'x25519'],
  // The server accepts SecP384r1MLKEM1024 in its post-quantum tier.
  [{}, { ecdhCurve: '*SecP384r1MLKEM1024:*X25519' }, 'SecP384r1MLKEM1024'],
  // The default client sends a P-384 key share, which a server that prefers
  // P-384 within a single tier selects.
  [{ ecdhCurve: 'secp384r1:X25519' }, {}, 'secp384r1'],
  // TLSv1.2 has no key shares, so the server picks its first supported group.
  [{}, { maxVersion: 'TLSv1.2' }, 'secp384r1'],
  [{ ecdhCurve: 'SecP384r1MLKEM1024:DEFAULT' },
   { ecdhCurve: '*SecP384r1MLKEM1024:*X25519MLKEM768' },
   'SecP384r1MLKEM1024'],
];

if (!process.config.variables.node_shared_openssl) {
  // DEFAULT is the bundled OpenSSL's default list, which prefers X25519.
  tests.push(
    [{ ecdhCurve: 'DEFAULT' }, { ecdhCurve: '*secp384r1:X25519' }, 'x25519'],
  );
}

for (const [serverOptions, clientOptions, expected] of tests) {
  const server = tls.createServer({ key, cert, ...serverOptions },
                                  common.mustCall((conn) => {
                                    assert.strictEqual(
                                      conn.getNegotiatedGroup(), expected);
                                    conn.end();
                                  }));
  server.listen(0, common.mustCall(() => {
    const client = tls.connect({
      port: server.address().port,
      rejectUnauthorized: false,
      ...clientOptions,
    }, common.mustCall(() => {
      assert.strictEqual(client.getNegotiatedGroup(), expected);
      client.end();
      server.close();
    }));
  }));
}
