// Flags: --experimental-quic --no-warnings --expose-gc

// Test: a client session whose TLS setup fails is rejected cleanly.
// OpenSSL rejects a server name longer than 255 bytes, which makes TLS
// session setup fail. connect() must throw instead of crashing, and the
// endpoint must keep working: the failed session was never added to it,
// so it must not disturb the endpoint's session bookkeeping, nor keep the
// endpoint (and so the process) alive.

import { hasQuic, skip, mustCall } from '../common/index.mjs';
import assert from 'node:assert';
import * as fixtures from '../common/fixtures.mjs';

if (!hasQuic) {
  skip('QUIC is not enabled');
}

const { listen, connect, QuicEndpoint } = await import('node:quic');
const { createPrivateKey } = await import('node:crypto');

const key = createPrivateKey(fixtures.readKey('agent1-key.pem'));
const cert = fixtures.readKey('agent1-cert.pem');

const serverEndpoint = await listen(mustCall(async (serverSession) => {
  await serverSession.opened;
  serverSession.close();
}), {
  sni: { '*': { keys: [key], certs: [cert] } },
  alpn: ['quic-test'],
});

// With an endpoint created by connect(). If the failed connect left that
// endpoint referenced, this test would never exit.
await assert.rejects(connect(serverEndpoint.address, {
  alpn: 'quic-test',
  reuseEndpoint: false,
  servername: 'a'.repeat(256),
  verifyPeer: 'manual',
}), {
  code: 'ERR_INVALID_STATE',
  message: /Failed to set server name/,
});

// With an explicit endpoint.
const endpoint = new QuicEndpoint();

await assert.rejects(connect(serverEndpoint.address, {
  alpn: 'quic-test',
  endpoint,
  servername: 'a'.repeat(256),
  verifyPeer: 'manual',
}), {
  code: 'ERR_INVALID_STATE',
  message: /Failed to set server name/,
});

globalThis.gc();

// The same endpoint can still connect.
const clientSession = await connect(serverEndpoint.address, {
  alpn: 'quic-test',
  endpoint,
  servername: 'localhost',
  verifyPeer: 'manual',
});
await clientSession.opened;
await clientSession.closed;

await endpoint.close();
await serverEndpoint.close();
