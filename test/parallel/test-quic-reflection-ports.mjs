// Flags: --experimental-quic --no-warnings

// Test: packets from the source ports of UDP services commonly abused for
// reflection attacks are dropped by default, and accepted when
// blockReflectionPorts is false.

import { hasQuic, skip, mustCall } from '../common/index.mjs';
import assert from 'node:assert';
import dgram from 'node:dgram';
import { once } from 'node:events';

if (!hasQuic) {
  skip('QUIC is not enabled');
}

const { listen, connect } = await import('../common/quic.mjs');
const { QuicEndpoint } = await import('node:quic');

// Unprivileged ports on the reflection list. Use the first one that is free.
async function findFreeReflectionPort() {
  for (const port of [3702, 5355, 1900, 11211]) {
    const socket = dgram.createSocket('udp4');
    try {
      socket.bind(port, '127.0.0.1');
      await once(socket, 'listening');
      return port;
    } catch {
      // The port is in use; try the next one.
    } finally {
      socket.close();
    }
  }
}

const port = await findFreeReflectionPort();
if (port === undefined) {
  skip('No reflection port is free');
}

const serverAddress = { address: '127.0.0.1', port: 0 };

// --- Dropped by default ---
{
  const serverEndpoint = await listen(mustCall(0), {
    endpoint: { address: serverAddress },
  });
  const clientEndpoint = new QuicEndpoint({
    address: { address: '127.0.0.1', port },
  });

  const client = await connect(serverEndpoint.address, {
    endpoint: clientEndpoint,
    handshakeTimeout: 500,
    onerror: mustCall((err) => {
      assert.strictEqual(err.code, 'ERR_QUIC_TRANSPORT_ERROR');
    }),
  });
  await assert.rejects(client.opened, { code: 'ERR_QUIC_TRANSPORT_ERROR' });

  assert.ok(serverEndpoint.stats.reflectionPacketsBlocked > 0n);
  assert.strictEqual(serverEndpoint.stats.serverSessions, 0n);
  assert.strictEqual(serverEndpoint.stats.retryCount, 0n);

  await clientEndpoint.close();
  await serverEndpoint.close();
}

// --- Accepted when blockReflectionPorts is false ---
{
  const serverEndpoint = await listen(mustCall(async (serverSession) => {
    await serverSession.opened;
    serverSession.close();
  }), {
    endpoint: { address: serverAddress, blockReflectionPorts: false },
  });
  const clientEndpoint = new QuicEndpoint({
    address: { address: '127.0.0.1', port },
  });

  const client = await connect(serverEndpoint.address, {
    endpoint: clientEndpoint,
  });
  await client.opened;
  await client.closed;

  assert.strictEqual(serverEndpoint.stats.reflectionPacketsBlocked, 0n);

  await clientEndpoint.close();
  await serverEndpoint.close();
}
