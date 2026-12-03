// Flags: --experimental-dtls --no-warnings

// Test: DTLS takes its curve default from node:tls, reading it when each
// context is created.

import { hasCrypto, mustCall, mustNotCall, skip } from '../common/index.mjs';
import * as fixtures from '../common/fixtures.mjs';
import assert from 'node:assert';
import tls from 'node:tls';

if (!hasCrypto) {
  skip('missing crypto');
}

if (!process.features.dtls) {
  skip('DTLS is not enabled');
}

const { connect, createSecureContext, listen } = await import('node:dtls');

const HOST = '127.0.0.1';
const cert = fixtures.readKey('agent1-cert.pem').toString();
const key = fixtures.readKey('agent1-key.pem').toString();

const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };

async function handshake(serverOptions, clientOptions) {
  const endpoint = listen((session) => {
    session.onerror = () => {};
  }, { cert, key, host: HOST, port: 0, ...serverOptions });
  const client = connect(HOST, endpoint.address.port, {
    rejectUnauthorized: false, handshakeTimeout: 2000, ...clientOptions,
  });
  try {
    await client.opened;
    const cipher = client.cipher.name;
    await client.close();
    return cipher;
  } finally {
    client.destroy();
    await endpoint.close();
  }
}

async function withDefault(name, value, fn) {
  const saved = tls[name];
  tls[name] = value;
  try {
    return await fn();
  } finally {
    tls[name] = saved;
  }
}

// The server's groups come from the default; a client offering none of them
// cannot complete a handshake. DTLS 1.3 is used as every handshake needs a key
// share, whereas DTLS 1.2 can fall back to a suite without ECDHE.
await withDefault('DEFAULT_ECDH_CURVE', 'P-384', mustCall(async () => {
  const server = { ...V13 };
  assert.ok(await handshake(server, { ...V13, ecdhCurve: 'P-384' }));
  await assert.rejects(handshake(server, { ...V13, ecdhCurve: 'P-256' }),
                       /handshake failure/);
}));

// OpenSSL accepts an empty group list, which leaves no key exchange at all.
for (const ecdhCurve of ['', ' ']) {
  assert.throws(() => createSecureContext({ ecdhCurve }), {
    code: 'ERR_INVALID_ARG_VALUE',
  });
}
assert.throws(() => createSecureContext({ ecdhCurve: null }), {
  code: 'ERR_INVALID_ARG_TYPE',
});

await withDefault('DEFAULT_ECDH_CURVE', 'not-a-curve', mustCall(async () => {
  assert.throws(() => createSecureContext(), {
    code: 'ERR_CRYPTO_OPERATION_FAILED',
  });
  assert.throws(() => listen(mustNotCall(), {
    cert, key, host: HOST, port: 0,
  }), { code: 'ERR_CRYPTO_OPERATION_FAILED' });
}));
