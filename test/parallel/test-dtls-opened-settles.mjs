// Flags: --experimental-dtls --no-warnings

// Test: session.opened always settles.
//
// close(), destroy() and a peer-initiated close settled `closed` but never
// `opened`. Tearing a session down before its handshake finished therefore
// left anyone awaiting `opened` waiting forever, with no error and no timeout.

import { hasCrypto, mustCall, skip } from '../common/index.mjs';
import { setTimeout } from 'node:timers/promises';
import * as fixtures from '../common/fixtures.mjs';
import assert from 'node:assert';

if (!hasCrypto) {
  skip('missing crypto');
}

if (!process.features.dtls) {
  skip('DTLS is not enabled');
}

const { connect, listen } = await import('node:dtls');

const cert = fixtures.readKey('agent1-cert.pem');
const key = fixtures.readKey('agent1-key.pem');
const ca = fixtures.readKey('ca1-cert.pem');

const V12 = { minVersion: 'DTLSv1.2', maxVersion: 'DTLSv1.2' };
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };

async function sleep(n) {
  await setTimeout(1000);
  return 'pending';
}

// Resolves to the promise's outcome, or 'pending' if it has not settled by
// the time the microtask queue and a timer have both drained. Awaiting
// `opened` directly would hang the test rather than fail it.
function outcome(promise) {
  return Promise.race([
    promise.then(() => 'resolved', (err) => err),
    sleep(1000),
  ]);
}

function newClient(versions) {
  const endpoint = listen(() => {}, {
    cert, key, host: '127.0.0.1', port: 0, ...versions,
  });
  const client = connect('127.0.0.1', endpoint.address.port, {
    servername: 'agent1', ca: [ca], ...versions,
  });
  return { endpoint, client };
}

// close() before the handshake completes.
{
  const { endpoint, client } = newClient();
  client.close();

  const result = await outcome(client.opened);
  if (result === 'pending') assert.fail('opened must not hang after close()');
  assert.strictEqual(result.code, 'ERR_INVALID_STATE');
  assert.match(result.message, /before the handshake completed/);

  await endpoint.close();
}

// destroy() with no error before the handshake completes.
{
  const { endpoint, client } = newClient();
  client.destroy();

  const result = await outcome(client.opened);
  if (result === 'pending') assert.fail('opened must not hang after destroy()');
  assert.strictEqual(result.code, 'ERR_INVALID_STATE');

  await endpoint.close();
}

// destroy(error) reports that error, rather than a generic one, so a caller
// awaiting opened learns the same thing as one awaiting closed.
{
  const { endpoint, client } = newClient();
  const boom = new Error('boom');
  client.destroy(boom);

  const result = await outcome(client.opened);
  assert.strictEqual(result, boom);
  assert.strictEqual(await outcome(client.closed), boom);

  await endpoint.close();
}

// A completed handshake still resolves, and a later close must not overwrite
// that with a rejection.
for (const versions of [V12, V13]) {
  const { endpoint, client } = newClient(versions);
  await client.opened;

  await client.close();
  assert.strictEqual(await outcome(client.opened), 'resolved');

  await endpoint.close();
}

// A handshake that fails on its own reports the real reason; teardown must
// not replace it with the generic teardown error.
for (const versions of [V12, V13]) {
  // The client's alert fails the server's session too. It is waited for, so
  // that the session is not torn down by endpoint.close() instead.
  const serverFailed = Promise.withResolvers();
  const endpoint = listen(mustCall((session) => {
    session.onerror = mustCall((err) => {
      assert.match(err.message, /alert unknown ca/);
      serverFailed.resolve();
    });
  }), {
    cert, key, host: '127.0.0.1', port: 0, ...versions,
  });
  // No CA for this server, so verification fails during the handshake.
  const client = connect('127.0.0.1', endpoint.address.port, {
    servername: 'agent1', rejectUnauthorized: true, ...versions,
  });

  const result = await outcome(client.opened);
  if (result === 'pending') assert.fail('opened must not hang on failure');
  if (result === 'resolved') assert.fail('a failed handshake must not resolve');
  assert.doesNotMatch(result.message, /before the handshake completed/,
                      'the real handshake failure must survive teardown');
  // The closed promise rejects with the same error.
  assert.strictEqual(await outcome(client.closed), result);

  await serverFailed.promise;
  await endpoint.close();
}

// Destroying an endpoint settles the promises of the sessions it holds.
//
// The binding destroys those sessions but emits no callback for them, so
// anything awaiting one waited for a session that no longer existed. The
// documentation says the promise always settles and awaiting it cannot hang.
for (const versions of [V12, V13]) {
  const arrived = Promise.withResolvers();
  let serverSession;

  const endpoint = listen((session) => {
    serverSession = session;
    arrived.resolve();
  }, { cert, key, host: '127.0.0.1', port: 0, ...versions });

  const client = connect('127.0.0.1', endpoint.address.port, {
    rejectUnauthorized: false, ...versions,
  });
  await client.opened;
  await arrived.promise;

  endpoint.destroy();

  await serverSession.closed;
  assert.strictEqual(serverSession.destroyed, true);

  await client.close();
}

// The endpoint's error reaches them, rather than being reported only on the
// endpoint while the sessions resolve as though nothing went wrong.
for (const versions of [V12, V13]) {
  const arrived = Promise.withResolvers();
  let serverSession;

  const endpoint = listen((session) => {
    serverSession = session;
    arrived.resolve();
  }, { cert, key, host: '127.0.0.1', port: 0, ...versions });

  const client = connect('127.0.0.1', endpoint.address.port, {
    rejectUnauthorized: false, ...versions,
  });
  await client.opened;
  await arrived.promise;

  const failure = new Error('endpoint went away');
  endpoint.destroy(failure);

  await assert.rejects(serverSession.closed, { message: 'endpoint went away' });
  await assert.rejects(endpoint.closed, { message: 'endpoint went away' });

  await client.close();
}

// A session torn down mid-handshake settles both of its promises, not just
// the one the peer's departure would settle.
for (const versions of [V12, V13]) {
  const endpoint = listen(() => {}, {
    cert, key, host: '127.0.0.1', port: 0, ...versions,
  });
  const client = connect('127.0.0.1', endpoint.address.port, {
    handshakeTimeout: 500,
    rejectUnauthorized: false,
    ...versions,
  });

  // Before the handshake can finish.
  endpoint.destroy();
  await assert.rejects(client.opened, { name: 'Error' });
  await assert.rejects(client.closed, { name: 'Error' });
  // close() on the failed session returns that same rejected promise.
  assert.strictEqual(client.close(), client.closed);
}
