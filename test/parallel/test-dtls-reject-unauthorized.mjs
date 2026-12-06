// Flags: --experimental-dtls --no-warnings

// Test: rejectUnauthorized gates certificate-chain verification. A certificate
// that does not chain to a trusted CA is rejected when rejectUnauthorized is
// true and accepted when it is false.

import { hasCrypto, skip, mustCall } from '../common/index.mjs';
import assert from 'node:assert';
import * as fixtures from '../common/fixtures.mjs';

if (!hasCrypto) {
  skip('missing crypto');
}

if (!process.features.dtls) {
  skip('DTLS is not enabled');
}

const { listen, connect } = await import('node:dtls');

const cert = fixtures.readKey('agent1-cert.pem').toString();
const key = fixtures.readKey('agent1-key.pem').toString();

const V12 = { minVersion: 'DTLSv1.2', maxVersion: 'DTLSv1.2' };
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };

// Case 1: with rejectUnauthorized, a certificate that does not chain to a
// trusted CA fails verification. The servername matches the certificate, so
// the failure is the untrusted chain and not an identity mismatch. No `ca` is
// supplied, so only the system-default CAs are trusted (which do not include
// this test's CA).
for (const versions of [V12, V13]) {
  // The client's unknown_ca alert fails the server's session. It is waited
  // for, so that the session is not torn down by server.close() instead.
  const serverFailed = Promise.withResolvers();
  const server = listen(mustCall((session) => {
    session.onerror = mustCall((err) => {
      assert.match(err.message, /alert unknown ca/);
      serverFailed.resolve();
    });
  }), {
    cert, key, port: 0, host: '127.0.0.1', ...versions,
  });

  const client = connect('127.0.0.1', server.address.port, {
    rejectUnauthorized: true,
    servername: 'agent1',
    ...versions,
  });

  await assert.rejects(client.opened, /certificate verify failed/i);
  await assert.rejects(client.closed, /certificate verify failed/i);

  await client.endpoint.closed;
  await serverFailed.promise;
  await server.close();
}

// Case 2: the same untrusted certificate is accepted when verification is off.
for (const versions of [V12, V13]) {
  const server = listen(mustCall(), {
    cert, key, port: 0, host: '127.0.0.1', ...versions,
  });

  const client = connect('127.0.0.1', server.address.port, {
    rejectUnauthorized: false,
    ...versions,
  });

  const { protocol } = await client.opened;
  assert.match(protocol, /DTLS/i);

  await client.close();
  await server.close();
}
