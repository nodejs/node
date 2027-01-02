'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('node:assert');
const tls = require('node:tls');
const fixtures = require('../common/fixtures');
const { isBoringSSL } = require('../common/crypto');

for (const maxDHSize of [0, -1, 1.5, Infinity, -Infinity, NaN]) {
  assert.throws(() => tls.connect({ maxDHSize }), {
    code: 'ERR_OUT_OF_RANGE',
    name: 'RangeError',
  });
}

for (const maxDHSize of [true, false, null, undefined, {}, [], '', '1']) {
  assert.throws(() => tls.connect({ maxDHSize }), {
    code: 'ERR_INVALID_ARG_TYPE',
    name: 'TypeError',
  });
}

// An explicit maximum cannot be lower than the minimum.
for (const options of [
  { maxDHSize: 1023 },
  { minDHSize: 2048, maxDHSize: 2047 },
  { minDHSize: 2048.5, maxDHSize: 2048 },
  { minDHSize: Infinity, maxDHSize: 10000 },
]) {
  assert.throws(() => tls.connect(options), {
    code: 'ERR_OUT_OF_RANGE',
    name: 'RangeError',
    message: /options\.maxDHSize/,
  });
}

if (isBoringSSL) {
  require('../common/boringssl').assertFiniteFieldDheUnsupported();
} else {
  const server = tls.createServer({
    key: fixtures.readKey('agent2-key.pem'),
    cert: fixtures.readKey('agent2-cert.pem'),
    dhparam: 'auto',
    ciphers: 'DHE-RSA-AES128-GCM-SHA256',
  }, (socket) => {
    socket.on('error', () => {});
    socket.end();
  });

  const connect = (options) => new Promise((resolve, reject) => {
    const client = tls.connect({
      port: server.address().port,
      rejectUnauthorized: false,
      maxVersion: 'TLSv1.2',
      ...options,
    }, () => resolve(client.getEphemeralKeyInfo()));
    client.on('error', reject);
    client.resume();
  });

  server.listen(0, common.mustCall(async () => {
    // Default limits accept the parameters offered by the server.
    const { type, size } = await connect({});
    assert.strictEqual(type, 'DH');
    assert.ok(size >= 1024 && size <= 10000, `unexpected size ${size}`);

    // A minimum above the default maximum is still allowed.
    await assert.rejects(connect({ minDHSize: 10001 }), {
      code: 'ERR_TLS_DH_PARAM_SIZE',
    });

    // Parameters exactly as large as maxDHSize are accepted.
    const exact = await connect({ maxDHSize: size });
    assert.strictEqual(exact.size, size);
    const pinned = await connect({ minDHSize: size, maxDHSize: size });
    assert.strictEqual(pinned.size, size);

    await assert.rejects(connect({ maxDHSize: size - 1 }), {
      code: 'ERR_TLS_DH_PARAM_SIZE',
      message: `DH parameter size ${size} is greater than ${size - 1}`,
    });

    server.close();
  }));
}
