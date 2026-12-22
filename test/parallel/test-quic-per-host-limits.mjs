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
    endpoint: { sessionCreationBurst: 1, sessionCreationRate: 0.001 },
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

// --- A rate of 0 disables the session creation rate limit ---
{
  const serverEndpoint = await listen(mustCall(async (serverSession) => {
    await serverSession.opened;
    serverSession.close();
  }, 2), {
    endpoint: { sessionCreationBurst: 1, sessionCreationRate: 0 },
  });

  for (let n = 0; n < 2; n++) {
    const client = await connect(serverEndpoint.address, {
      reuseEndpoint: false,
    });
    await client.opened;
    await client.closed;
  }

  assert.strictEqual(serverEndpoint.stats.sessionCreationRateLimited, 0n);

  await serverEndpoint.close();
}

// --- The session creation rate limit is disabled by default ---
// With only the burst set, the default rate of 0 leaves the limit disabled.
{
  const serverEndpoint = await listen(mustCall(async (serverSession) => {
    await serverSession.opened;
    serverSession.close();
  }, 2), {
    endpoint: { sessionCreationBurst: 1 },
  });

  for (let n = 0; n < 2; n++) {
    const client = await connect(serverEndpoint.address, {
      reuseEndpoint: false,
    });
    await client.opened;
    await client.closed;
  }

  assert.strictEqual(serverEndpoint.stats.sessionCreationRateLimited, 0n);

  await serverEndpoint.close();
}

// --- Stateless responses are not limited per host ---
// Stateless responses go to unvalidated, possibly spoofed, addresses, so a
// per-host limit would let an attacker deny service to a client. Version
// negotiation stands in for retry and immediate close: with the global
// budget left at its default, each client gets its response.
{
  const bogusVersion = 0x1a1a1a1a;
  const serverEndpoint = await listen(mustCall(0));

  for (let n = 0; n < 2; n++) {
    const client = await connect(serverEndpoint.address, {
      reuseEndpoint: false,
      version: bogusVersion,
      onversionnegotiation: mustCall(),
      onerror: mustCall((err) => {
        assert.strictEqual(err.code, 'ERR_QUIC_VERSION_NEGOTIATION_ERROR');
      }),
    });
    await assert.rejects(client.closed, {
      code: 'ERR_QUIC_VERSION_NEGOTIATION_ERROR',
    });
  }

  assert.strictEqual(serverEndpoint.stats.versionNegotiationCount, 2n);
  assert.strictEqual(serverEndpoint.stats.versionNegotiationRateLimited, 0n);

  await serverEndpoint.close();
}

// --- Connection limit: only validated clients are refused ---
// Only sessions from validated addresses count toward maxConnectionsPerHost.
// The first client is accepted without a Retry and counted once its
// handshake completes. The second client, from the same host, has not been
// validated, so it is sent a Retry rather than refused outright, and is
// refused once the Retry has validated its address. After the first client
// closes, a third client can connect again.
async function connectionLimitTest(endpointOptions, expectRetry) {
  const serverOpened = [];
  const serverClosed = [];
  const serverEndpoint = await listen(mustCall(async (serverSession) => {
    serverOpened.push(serverSession.opened);
    serverClosed.push(serverSession.closed);
    await Promise.all([serverSession.opened, serverSession.closed]);
  }, 2), {
    endpoint: { maxConnectionsPerHost: 1, ...endpointOptions },
  });

  const client1 = await connect(serverEndpoint.address, {
    reuseEndpoint: false,
  });
  await client1.opened;
  // client1 is counted once the server's side of its handshake completes,
  // which can be after the client's side does.
  await serverOpened[0];
  assert.strictEqual(serverEndpoint.stats.retryCount, 0n);

  const client2 = await connect(serverEndpoint.address, {
    reuseEndpoint: false,
    onerror: mustCall((err) => {
      assert.strictEqual(err.code, 'ERR_QUIC_TRANSPORT_ERROR');
    }),
  });
  await assert.rejects(client2.opened, { code: 'ERR_QUIC_TRANSPORT_ERROR' });
  assert.strictEqual(serverEndpoint.stats.retryCount > 0n, expectRetry);

  // Once the server has destroyed its session for client1, the host is no
  // longer at the limit.
  await client1.close();
  await serverClosed[0];

  const client3 = await connect(serverEndpoint.address, {
    reuseEndpoint: false,
  });
  await client3.opened;
  await client3.close();

  await serverEndpoint.close();
}

await connectionLimitTest({}, true);
// With address validation disabled, no Retry is sent and the client is
// refused.
await connectionLimitTest({ validateAddress: false }, false);
