// Flags: --experimental-dtls --no-warnings

// Test: a client connect() whose handshake fails must tear down its internally
// owned endpoint, so the event loop can drain. Regression test for a failed
// connect leaking the endpoint (and hanging the process).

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
const ca = fixtures.readKey('ca1-cert.pem').toString();

const V12 = { minVersion: 'DTLSv1.2', maxVersion: 'DTLSv1.2' };
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };

for (const versions of [V12, V13]) {
  // The client rejects the certificate mid-handshake and tells the server so
  // with a bad_certificate alert, which fails this server session. Waiting
  // for that before closing the server keeps the session from being torn
  // down by the close instead, depending on which the server reads first.
  const serverFailed = Promise.withResolvers();
  const server = listen(mustCall((serverSession) => {
    serverSession.onerror = mustCall((err) => {
      assert.match(err.message, /alert bad certificate/);
      serverFailed.resolve();
    });
  }), {
    cert, key, port: 0, host: '127.0.0.1', ...versions,
  });

  // A servername that does not match the certificate, under rejectUnauthorized,
  // makes the client's handshake fail during verification.
  const session = connect('127.0.0.1', server.address.port, {
    ca: [ca],
    rejectUnauthorized: true,
    servername: 'wrong.example.com',
    ...versions,
  });

  await assert.rejects(session.opened, /certificate verify failed/i);
  await assert.rejects(session.closed, /certificate verify failed/i);

  // The failed connect must have closed its internally-owned endpoint. Without
  // that, this await never settles and the test times out.
  await session.endpoint.closed;

  await serverFailed.promise;
  await server.close();
}
