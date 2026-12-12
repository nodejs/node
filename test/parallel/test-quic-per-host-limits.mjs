// Flags: --experimental-quic --no-warnings

// Test: per-host limits are keyed by host, not by socket address.
// Each client below uses its own endpoint, and so its own source port, on
// 127.0.0.1. A per-host budget used up by the first client must also apply
// to the second; changing the source port must not give a fresh budget.

import { hasQuic, skip, mustCall } from '../common/index.mjs';
import assert from 'node:assert';

if (!hasQuic) {
  skip('QUIC is not enabled');
}

const { listen, connect } = await import('../common/quic.mjs');

// --- Session creation rate limit ---
{
  const serverEndpoint = await listen(mustCall(async (serverSession) => {
    await serverSession.opened;
    serverSession.close();
  }), {
    endpoint: { sessionCreationBurst: 1, sessionCreationRate: 0 },
  });

  const client1 = await connect(serverEndpoint.address, {
    reuseEndpoint: false,
  });
  await client1.opened;
  await client1.closed;

  // The server drops this client's Initial packets, so it times out.
  const client2 = await connect(serverEndpoint.address, {
    reuseEndpoint: false,
    handshakeTimeout: 500,
    onerror: mustCall((err) => {
      assert.strictEqual(err.code, 'ERR_QUIC_TRANSPORT_ERROR');
    }),
  });
  await assert.rejects(client2.opened, { code: 'ERR_QUIC_TRANSPORT_ERROR' });

  assert.ok(serverEndpoint.stats.sessionCreationRateLimited > 0n);

  await serverEndpoint.close();
}

// --- Stateless response rate limit ---
// Version negotiation stands in for all stateless responses, which share
// the per-host budget. The global version negotiation budget is left at
// its default, so only the per-host budget can stop the second response.
{
  const bogusVersion = 0x1a1a1a1a;
  const serverEndpoint = await listen(mustCall(0), {
    endpoint: {
      statelessResponseBurstPerHost: 1,
      statelessResponseRatePerHost: 0,
    },
  });

  const client1 = await connect(serverEndpoint.address, {
    reuseEndpoint: false,
    version: bogusVersion,
    onversionnegotiation: mustCall(),
    onerror: mustCall((err) => {
      assert.strictEqual(err.code, 'ERR_QUIC_VERSION_NEGOTIATION_ERROR');
    }),
  });
  await assert.rejects(client1.closed, {
    code: 'ERR_QUIC_VERSION_NEGOTIATION_ERROR',
  });

  // No version negotiation packet comes back, so this client times out.
  const client2 = await connect(serverEndpoint.address, {
    reuseEndpoint: false,
    version: bogusVersion,
    handshakeTimeout: 500,
    onerror: mustCall((err) => {
      assert.strictEqual(err.code, 'ERR_QUIC_TRANSPORT_ERROR');
    }),
  });
  await assert.rejects(client2.opened, { code: 'ERR_QUIC_TRANSPORT_ERROR' });

  assert.strictEqual(serverEndpoint.stats.versionNegotiationCount, 1n);
  assert.ok(serverEndpoint.stats.versionNegotiationRateLimited > 0n);

  await serverEndpoint.close();
}
