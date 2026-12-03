// Flags: --experimental-quic --no-warnings

// Test: the default groups let a client handshake with a server that
// accepts only X25519MLKEM768 and with a server that accepts only X25519.

import { hasQuic, skip, mustCall } from '../common/index.mjs';
import assert from 'node:assert';
import * as fixtures from '../common/fixtures.mjs';

if (!hasQuic) {
  skip('QUIC is not enabled');
}

const { listen, connect } = await import('node:quic');
const { createPrivateKey } = await import('node:crypto');

const key = createPrivateKey(fixtures.readKey('agent1-key.pem'));
const cert = fixtures.readKey('agent1-cert.pem');

for (const groups of ['X25519MLKEM768', 'X25519']) {
  const serverEndpoint = await listen(mustCall(async (serverSession) => {
    await serverSession.opened;
    serverSession.close();
  }), {
    sni: { '*': { keys: [key], certs: [cert] } },
    alpn: ['quic-test'],
    groups,
  });

  const clientSession = await connect(serverEndpoint.address, {
    alpn: 'quic-test',
    verifyPeer: 'manual',
    servername: 'localhost',
  });

  const info = await clientSession.opened;
  assert.strictEqual(info.cipherVersion, 'TLSv1.3');

  await clientSession.closed;
  await serverEndpoint.close();
}
