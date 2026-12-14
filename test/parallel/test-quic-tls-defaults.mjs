// Flags: --experimental-quic --no-warnings

// Test: QUIC takes its key exchange group default from node:tls.

import { hasQuic, skip, mustCall } from '../common/index.mjs';
import assert from 'node:assert';
import tls from 'node:tls';

if (!hasQuic) {
  skip('QUIC is not enabled');
}

const { listen, connect } = await import('../common/quic.mjs');

async function handshake(serverOptions = {}, clientOptions = {}) {
  const endpoint = await listen(mustCall(async (session) => {
    await session.opened;
    session.close();
  }), serverOptions);
  const session = await connect(endpoint.address, {
    servername: 'localhost',
    ...clientOptions,
  });
  await session.opened;
  const { ephemeralKeyInfo } = session;
  await session.closed;
  await endpoint.close();
  return { ephemeralKeyInfo };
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

// By default, key exchange uses a hybrid post-quantum group.
{
  const { ephemeralKeyInfo } = await handshake();
  assert.strictEqual(ephemeralKeyInfo.name, 'X25519MLKEM768');
}

// The default is read from node:tls when each context is created.
await withDefault('DEFAULT_ECDH_CURVE', 'P-256', mustCall(async () => {
  const { ephemeralKeyInfo } = await handshake();
  assert.strictEqual(ephemeralKeyInfo.name, 'prime256v1');
}));

const unreachable = '127.0.0.1:1';

// OpenSSL accepts an empty group list, which leaves no key exchange at all.
await assert.rejects(connect(unreachable, { groups: '' }), {
  code: 'ERR_INVALID_ARG_VALUE',
});
await assert.rejects(connect(unreachable, { groups: 'not-a-group' }), {
  code: 'ERR_INVALID_STATE',
  message: /Invalid cipher groups/,
});
await withDefault('DEFAULT_ECDH_CURVE', 'not-a-group', mustCall(async () => {
  await assert.rejects(connect(unreachable), {
    code: 'ERR_INVALID_STATE',
    message: /Invalid cipher groups/,
  });
}));
