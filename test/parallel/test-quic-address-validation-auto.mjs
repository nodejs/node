// Flags: --experimental-quic --no-warnings

// Test: validateAddress: 'auto' only sends Retry packets while at least
// retryThreshold server sessions have handshakes in progress.

import { hasQuic, skip, mustCall, expectsError } from '../common/index.mjs';
import assert from 'node:assert';
import { setTimeout } from 'node:timers/promises';

if (!hasQuic) {
  skip('QUIC is not enabled');
}

const { listen, connect } = await import('../common/quic.mjs');

async function connectAndClose(address) {
  const client = await connect(address, { reuseEndpoint: false });
  await client.opened;
  await client.closed;
}

function serverCallback(count) {
  return mustCall(async (serverSession) => {
    await serverSession.opened;
    serverSession.close();
  }, count);
}

// --- Below the threshold, no Retry is sent ---
{
  const serverEndpoint = await listen(serverCallback(1), {
    endpoint: { validateAddress: 'auto' },
  });
  await connectAndClose(serverEndpoint.address);
  assert.strictEqual(serverEndpoint.stats.retryCount, 0n);
  await serverEndpoint.close();
}

// --- At the threshold, a Retry is sent and the handshake completes ---
{
  const serverEndpoint = await listen(serverCallback(1), {
    endpoint: { validateAddress: 'auto', retryThreshold: 0 },
  });
  await connectAndClose(serverEndpoint.address);
  assert.ok(serverEndpoint.stats.retryCount > 0n);
  await serverEndpoint.close();
}

// --- 'auto' is the default ---
// No Retry is sent below the threshold, so validation is not always on, and
// one is sent at the threshold, so it is not off.
{
  const serverEndpoint = await listen(serverCallback(1));
  await connectAndClose(serverEndpoint.address);
  assert.strictEqual(serverEndpoint.stats.retryCount, 0n);
  await serverEndpoint.close();
}
{
  const serverEndpoint = await listen(serverCallback(1), {
    endpoint: { retryThreshold: 0 },
  });
  await connectAndClose(serverEndpoint.address);
  assert.ok(serverEndpoint.stats.retryCount > 0n);
  await serverEndpoint.close();
}

// --- A session stops counting once its handshake completes ---
// With a threshold of 1, a Retry is only sent while another handshake is in
// progress. The clients connect one after the other, so none is sent one.
{
  const serverEndpoint = await listen(serverCallback(2), {
    endpoint: { validateAddress: 'auto', retryThreshold: 1 },
  });
  await connectAndClose(serverEndpoint.address);
  await connectAndClose(serverEndpoint.address);
  assert.strictEqual(serverEndpoint.stats.retryCount, 0n);
  await serverEndpoint.close();
}

// --- A session stops counting when destroyed before its handshake ---
// The server rejects the first client's ALPN, so its session is destroyed
// without completing the handshake. That happens asynchronously, so later
// clients may still be sent a Retry for a short while. If the destroyed
// session were still counted, every later client would be sent one.
{
  const serverEndpoint = await listen(mustCall(async (serverSession) => {
    await serverSession.opened;
    serverSession.close();
  }, 1), {
    endpoint: { validateAddress: 'auto', retryThreshold: 1 },
    transportParams: { maxIdleTimeout: 1 },
  });

  const expected = { code: 'ERR_QUIC_TRANSPORT_ERROR' };
  const rejected = await connect(serverEndpoint.address, {
    reuseEndpoint: false,
    alpn: 'nonexistent-protocol',
    transportParams: { maxIdleTimeout: 1 },
    onerror: expectsError(expected),
  });
  await assert.rejects(rejected.closed, expected);

  // Wait until the rejected session is gone, which shows up as a Retry no
  // longer being sent.
  const deadline = Date.now() + 10_000;
  let retried = true;
  while (retried && Date.now() < deadline) {
    const before = serverEndpoint.stats.retryCount;
    // Only probe without completing a handshake while the rejected session
    // may still be counted, so that the server callback runs exactly once.
    const probe = await connect(serverEndpoint.address, {
      reuseEndpoint: false,
      handshakeTimeout: 250,
      alpn: 'nonexistent-protocol',
      onerror: mustCall(),
    });
    await probe.closed.catch(() => {});
    retried = serverEndpoint.stats.retryCount > before;
    if (retried) await setTimeout(100);
  }
  assert.strictEqual(retried, false);

  await connectAndClose(serverEndpoint.address);
  await serverEndpoint.close();
}
