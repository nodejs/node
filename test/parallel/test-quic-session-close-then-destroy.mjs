// Flags: --experimental-quic --no-warnings

// Calling destroy() on a session that is gracefully closing with open streams
// must not abort. destroy() destroys the streams first; removing the last one
// completes the graceful close from C++, which calls back into JavaScript
// while destroy() is still running.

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

const serverEndpoint = await listen(mustCall(async (session) => {
  session.onstream = () => {};
  await session.closed.catch(() => {});
}), {
  sni: { '*': { keys: [key], certs: [cert] } },
  alpn: 'quic-test',
});

const clientSession = await connect(serverEndpoint.address, {
  alpn: 'quic-test',
  servername: 'localhost',
  verifyPeer: 'manual',
});
await clientSession.opened;

const stream = await clientSession.createBidirectionalStream();
const closing = clientSession.close();
clientSession.destroy();

assert.strictEqual(clientSession.destroyed, true);
assert.strictEqual(stream.destroyed, true);
await closing;

await serverEndpoint.close();
