// Flags: --experimental-dtls --no-warnings --expose-internals

// Test: DTLS 1.3 is offered only with OpenSSL 4.1.1 or later. With an older
// (shared) OpenSSL, DTLS 1.2 is the default ceiling and asking for DTLS 1.3
// throws.

import { hasCrypto, skip } from '../common/index.mjs';
import * as fixtures from '../common/fixtures.mjs';
import assert from 'node:assert';

if (!hasCrypto) {
  skip('missing crypto');
}

if (!process.features.dtls) {
  skip('DTLS is not enabled');
}

const { connect, createSecureContext, listen } = await import('node:dtls');
const { internalBinding } = (await import('internal/test/binding')).default;
const { dtls13Supported } = internalBinding('dtls');

// process.versions.openssl is like '4.1.1' or '4.1.1+quic'.
const [major, minor, patch] = process.versions.openssl
  .match(/^(\d+)\.(\d+)\.(\d+)/).slice(1).map(Number);
const expected = major !== 4 ? major > 4 :
  minor !== 1 ? minor > 1 : patch >= 1;
assert.strictEqual(dtls13Supported, expected);

const HOST = '127.0.0.1';
const cert = fixtures.readKey('agent1-cert.pem').toString();
const key = fixtures.readKey('agent1-key.pem').toString();

// The defaults negotiate the newest version available.
{
  const endpoint = listen((session) => {
    session.onerror = () => {};
  }, { cert, key, host: HOST, port: 0 });
  const client = connect(HOST, endpoint.address.port, {
    rejectUnauthorized: false,
  });
  const { protocol } = await client.opened;
  assert.strictEqual(protocol, dtls13Supported ? 'DTLSv1.3' : 'DTLSv1.2');
  await client.close();
  await endpoint.close();
}

if (dtls13Supported) {
  createSecureContext({ minVersion: 'DTLSv1.3' });
  createSecureContext({ maxVersion: 'DTLSv1.3' });
} else {
  for (const [name, options] of [
    ['minVersion', { minVersion: 'DTLSv1.3' }],
    ['maxVersion', { maxVersion: 'DTLSv1.3' }],
    ['minVersion', { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' }],
  ]) {
    for (const make of [
      () => createSecureContext(options),
      () => listen(() => {}, { cert, key, host: HOST, port: 0, ...options }),
      () => connect(HOST, 1, options),
    ]) {
      assert.throws(make, {
        code: 'ERR_INVALID_ARG_VALUE',
        message: new RegExp(`options\\.${name}.*requires OpenSSL 4\\.1\\.1`),
      });
    }
  }
  // A cipher string of DTLS 1.3 suites alone has nothing to negotiate.
  assert.throws(
    () => createSecureContext({ ciphers: 'TLS_AES_128_GCM_SHA256' }),
    { code: 'ERR_INVALID_ARG_VALUE', message: /DTLS 1\.3 is not enabled/ });
}
