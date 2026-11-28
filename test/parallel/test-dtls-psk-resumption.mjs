// Flags: --experimental-dtls --no-warnings

// Test: a DTLS 1.3 client that offers both a session to resume and a
// pre-shared key, to a server with a psk callback.
//
// The two share one list in the ClientHello, the session's ticket first. A
// ticket is not an identity: the server must neither take it for the one
// identity it asks the callback about before the client's address is
// validated, nor choose a cipher suite by its hash instead of the key's.

import { hasCrypto, mustCall, skip } from '../common/index.mjs';
import * as fixtures from '../common/fixtures.mjs';
import assert from 'node:assert';

if (!hasCrypto) {
  skip('missing crypto');
}

if (!process.features.dtls) {
  skip('DTLS is not enabled');
}

const { connect, listen } = await import('node:dtls');

const HOST = '127.0.0.1';
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };
const KEY = Buffer.alloc(32, 0x42);
const IDENTITY = 'device-42';
const CERT = {
  cert: fixtures.readKey('agent1-cert.pem'),
  key: fixtures.readKey('agent1-key.pem'),
};

const SUITE = {
  sha256: /^TLS_(AES_128_GCM|CHACHA20_POLY1305)_SHA256$/,
  sha384: /^TLS_AES_256_GCM_SHA384$/,
};

// A server whose callback must be asked once per handshake, and only ever
// about the identity. Each has ticket keys of its own, so to a client coming
// back with a ticket from another it is a server that has restarted.
function serve(hash, handshakes, options) {
  const sessions = [];
  const endpoint = listen(mustCall((session) => {
    sessions.push(session);
  }, handshakes), {
    host: HOST, port: 0, ...V13, ...options,
    psk: mustCall((identity) => {
      assert.strictEqual(identity, IDENTITY);
      return { key: KEY, hash };
    }, handshakes),
  });
  return {
    endpoint,
    // A resumed handshake is done on the client before it is on the server.
    opened: () => Promise.all(sessions.map((session) => session.opened)),
  };
}

// Connects with the key, given as a callback so that the client offers suites
// of both hashes, SHA-256 first. Returns a ticket for the session.
async function handshake({ endpoint, opened }, hash, session) {
  const client = connect(HOST, endpoint.address.port, {
    psk: () => ({ identity: IDENTITY, key: KEY, hash }), session, ...V13,
  });
  const issued = Promise.withResolvers();
  client.onsessionticket = (ticket) => issued.resolve(ticket);
  await client.opened;
  assert.match(client.cipher.standardName, SUITE[hash]);
  // Authenticated by the key, not by the server's certificate.
  assert.strictEqual(client.peerCertificate, undefined);
  const ticket = await issued.promise;
  await opened();
  await client.close();
  return ticket;
}

for (const cert of [{}, CERT]) {
  for (const hash of ['sha256', 'sha384']) {
    // A ticket the server can still use.
    const first = serve(hash, 2, cert);
    const ticket = await handshake(first, hash);
    await handshake(first, hash, ticket);
    await first.endpoint.close();

    // One it cannot, having restarted: the key is used instead.
    const restarted = serve(hash, 1, cert);
    await handshake(restarted, hash, ticket);
    await restarted.endpoint.close();

    // Likewise, with the key now bound to the other hash than the ticket.
    const other = hash === 'sha256' ? 'sha384' : 'sha256';
    const rebound = serve(other, 1, cert);
    await handshake(rebound, other, ticket);
    await rebound.endpoint.close();
  }
}
