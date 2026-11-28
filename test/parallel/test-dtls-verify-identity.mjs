// Flags: --experimental-dtls --no-warnings

// Test: the DTLS client verifies the server certificate's identity (hostname
// or IP address) against the expected name, not merely that the certificate
// chains to a trusted CA. Also exercises that SNI is actually carried in the
// ClientHello (it is applied before the handshake begins).

import { hasCrypto, skip, mustCall, mustNotCall } from '../common/index.mjs';
import assert from 'node:assert';
import * as fixtures from '../common/fixtures.mjs';

if (!hasCrypto) {
  skip('missing crypto');
}

if (!process.features.dtls) {
  skip('DTLS is not enabled');
}

const { listen, connect } = await import('node:dtls');

// The agent1 certificate has CN=agent1 and no subjectAltName, so OpenSSL
// matches the identity "agent1" (via the subject CN) and rejects other names.
const cert = fixtures.readKey('agent1-cert.pem').toString();
const key = fixtures.readKey('agent1-key.pem').toString();
const ca = fixtures.readKey('ca1-cert.pem').toString();

const V12 = { minVersion: 'DTLSv1.2', maxVersion: 'DTLSv1.2' };
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };

// ---------------------------------------------------------------------------
// Case 1: a matching servername with rejectUnauthorized succeeds, and the
// server observes the SNI the client sent (proving it is in the ClientHello).
for (const versions of [V12, V13]) {
  const sawServername = Promise.withResolvers();

  const server = listen(mustCall((session) => {
    session.onhandshake = mustCall(() => {
      sawServername.resolve(session.servername);
    });
  }), { cert, key, port: 0, host: '127.0.0.1', ...versions });

  const { port } = server.address;

  const session = connect('127.0.0.1', port, {
    ca: [ca],
    rejectUnauthorized: true,
    servername: 'agent1',
    ...versions,
  });

  const { protocol } = await session.opened;
  assert.match(protocol, /DTLS/i);

  assert.strictEqual(await sawServername.promise, 'agent1');

  await session.close();
  await server.close();
}

// ---------------------------------------------------------------------------
// Case 2: a servername that does not match the certificate is rejected during
// the handshake, even though the certificate chain is otherwise valid.
for (const versions of [V12, V13]) {
  // The client aborts after verifying the certificate, so the server-side
  // handshake never completes: it fails on the client's bad_certificate
  // alert, which is waited for so that server.close() does not get there
  // first.
  const serverFailed = Promise.withResolvers();
  const server = listen(mustCall((session) => {
    session.onhandshake = mustNotCall();
    session.onerror = mustCall((err) => {
      assert.match(err.message, /alert bad certificate/);
      serverFailed.resolve();
    });
  }), { cert, key, port: 0, host: '127.0.0.1', ...versions });

  const { port } = server.address;

  const session = connect('127.0.0.1', port, {
    ca: [ca],
    rejectUnauthorized: true,
    servername: 'wrong.example.com',
    ...versions,
  });

  await assert.rejects(session.opened, /certificate verify failed/i);

  // Closing the session tears down the internally-owned client endpoint.
  // close() returns closed, which rejects with the handshake's error.
  await assert.rejects(session.close(), /certificate verify failed/i);
  await serverFailed.promise;
  await server.close();
}
