'use strict';
const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const { hasOpenSSL, hasFIPS, isBoringSSL } = require('../common/crypto');

if (isBoringSSL)
  common.skip('group names differ on BoringSSL');

const assert = require('assert');
const fixtures = require('../common/fixtures');
const tls = require('tls');

const key = fixtures.readKey('agent2-key.pem');
const cert = fixtures.readKey('agent2-cert.pem');

const tests = [
  [{ ecdhCurve: 'P-256' }, {}, hasOpenSSL(3) ? 'secp256r1' : undefined],
  [{ ecdhCurve: 'P-384' }, {}, hasOpenSSL(3) ? 'secp384r1' : undefined],
  [{ ecdhCurve: 'P-256' },
   { maxVersion: 'TLSv1.2', ciphers: 'ECDHE-RSA-AES256-GCM-SHA384' },
   hasOpenSSL(3) ? 'secp256r1' : undefined],
];

if (!hasFIPS(3)) {
  tests.push([{},
              { maxVersion: 'TLSv1.2', ciphers: 'AES256-SHA256' },
              undefined]);
}

if (hasOpenSSL(3, 5) && !hasFIPS()) {
  tests.push([{}, {}, 'X25519MLKEM768']);
}

function test([serverOptions, clientOptions, expected]) {
  const options = { key, cert, ...serverOptions };
  const server = tls.createServer(options, common.mustCall((conn) => {
    assert.strictEqual(conn.getNegotiatedGroup(), expected);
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
    assert.strictEqual(client.getNegotiatedGroup(), undefined);
  }));
}

tests.forEach(test);
