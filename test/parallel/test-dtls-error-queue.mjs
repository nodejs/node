// Flags: --experimental-dtls --no-warnings --expose-internals

// Test: DTLS does not leave entries behind in the OpenSSL error queue.
//
// The queue is per-thread and shared with every other OpenSSL consumer in the
// process. DTLS spends most of its time handling unauthenticated input, so
// failures are routine: rejected handshakes, and the accept path choking on
// malformed ClientHellos. An entry left behind is attributed to whatever
// OpenSSL operation runs next on the thread. Node.js's own crypto APIs now
// clear or mark the queue before they start, so none of them shows such a
// leak any more -- this test used to look for one in the error from
// crypto.createPrivateKey(), and passed with DTLS's draining removed -- so the
// queue is examined directly.

import { hasCrypto, mustCall, skip } from '../common/index.mjs';
import * as fixtures from '../common/fixtures.mjs';
import assert from 'node:assert';
import { default as binding } from 'internal/test/binding';

if (!hasCrypto) {
  skip('missing crypto');
}

if (!process.features.dtls) {
  skip('DTLS is not enabled');
}

const dgram = await import('node:dgram');

const { connect, listen } = await import('node:dtls');
const { peekErrorForTesting } = binding.internalBinding('dtls');

const cert = fixtures.readKey('agent1-cert.pem');
const key = fixtures.readKey('agent1-key.pem');
const ca1 = fixtures.readKey('ca1-cert.pem');
const ca2 = fixtures.readKey('ca2-cert.pem');

const V12 = { minVersion: 'DTLSv1.2', maxVersion: 'DTLSv1.2' };
const V13 = { minVersion: 'DTLSv1.3', maxVersion: 'DTLSv1.3' };

// Garbage that gets as far as OpenSSL. A datagram that could not be a
// ClientHello -- shorter than a record header and a handshake type, or not a
// handshake record -- is rejected before OpenSSL sees it, so these pass that
// screen: a DTLS handshake record carrying a client_hello, with what follows
// malformed. Under DTLS 1.2 they reach DTLSv1_listen(), and under DTLS 1.3 the
// pending handshake's SSL_do_handshake(); OpenSSL fails on them and queues
// errors.
const garbage = [
  // A handshake header claiming a body far longer than the fragment.
  [0xff, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 4, 0xde, 0xad, 0xbe, 0xef],
  // A fragment starting past the message's end.
  [0, 0, 4, 0, 0, 0, 0, 0x10, 0, 0, 4, 1, 2, 3, 4],
  // A consistent header around a body too short for a ClientHello.
  [0, 0, 4, 0, 0, 0, 0, 0, 0, 0, 0, 4, 0xfe, 0xfd, 0, 0],
].map((handshake, i) => {
  const record = Buffer.alloc(13);
  record[0] = 22;  // handshake
  record[1] = 0xfe;
  record[2] = 0xfd;  // DTLS 1.2, the record version DTLS 1.3 also uses
  record.writeUIntBE(i, 5, 6);  // sequence number
  record.writeUInt16BE(1 + handshake.length, 11);
  return Buffer.concat([record, Buffer.from([1]), Buffer.from(handshake)]);
});

for (const versions of [V12, V13]) {
  assert.strictEqual(peekErrorForTesting(), undefined);

  // The server accepts each session (cookie exchange completes) and only the
  // client rejects, so sessions do arrive here. Each then fails on the alert
  // the client sends, which the server has read by the time it has read the
  // garbage sent after it below.
  const endpoint = listen(mustCall((session) => {
    session.onerror = mustCall((err) => {
      assert.match(err.message, /alert unknown ca/);
    });
  }, 3), {
    cert, key, ca: [ca1], host: '127.0.0.1', port: 0, ...versions,
  });
  const { port } = endpoint.address;

  // 1. Rejected handshakes: the server certificate does not chain to ca2.
  for (let i = 0; i < 3; i++) {
    const client = connect('127.0.0.1', port, {
      servername: 'agent1',
      ca: [ca2],
      ...versions,
    });
    await assert.rejects(client.opened, /certificate verify failed/);
    await assert.rejects(client.closed, /certificate verify failed/);
  }
  assert.strictEqual(peekErrorForTesting(), undefined);

  // 2. Malformed ClientHellos. They are counted as received when the endpoint
  // has processed them, which is waited for by yielding to the event loop
  // rather than for a length of time. Completing a handshake behind them
  // would not do: building the client's context clears the queue.
  const socket = dgram.createSocket('udp4');
  const received = endpoint.stats.packetsReceived;
  const COUNT = 32;
  for (let i = 0; i < COUNT; i++) {
    await new Promise((resolve, reject) => {
      socket.send(garbage[i % garbage.length], port, '127.0.0.1',
                  (error) => (error ? reject(error) : resolve()));
    });
  }
  while (endpoint.stats.packetsReceived < received + BigInt(COUNT)) {
    await new Promise(setImmediate);
  }
  await new Promise((resolve) => socket.close(resolve));

  // None of it was turned away before reaching OpenSSL, and nothing OpenSSL
  // queued while failing on it is left behind.
  assert.strictEqual(endpoint.stats.serverRejectedCount, 0n);
  assert.strictEqual(peekErrorForTesting(), undefined);

  await endpoint.close();
}
