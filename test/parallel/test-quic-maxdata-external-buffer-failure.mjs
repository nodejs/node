// Flags: --experimental-quic --experimental-stream-iter --no-warnings

// Test: Quic maxdata updates on raw quic
// Client sends a body that precisely fills the session window size,
// and verifies that it is data transfer is not stalled.

import { hasQuic, skip } from '../common/index.mjs';
import * as assert from 'node:assert';
import { readFileSync } from 'node:fs';
import { setImmediate } from 'node:timers/promises';


if (!hasQuic) {
  skip('QUIC is not enabled');
}
const { listen, connect } = await import('node:quic');
const { createPrivateKey } = await import('node:crypto');

const tls = {
  keys: [createPrivateKey(readFileSync('test/fixtures/keys/agent1-key.pem'))],
  certs: [readFileSync('test/fixtures/keys/agent1-cert.pem')],
};
const WINDOW = 4096;
const serverRead = Promise.withResolvers();

// Server: holds the data unread (so no MAX_DATA window updates) until told to read.
const endpoint = await listen((session) => {
  session.onstream = async (stream) => {
    await serverRead.promise;
    // eslint-disable-next-line no-unused-vars
    for await (const _ of stream);
  };
}, { alpn: 'x', sni: { '*': tls }, transportParams: { initialMaxData: WINDOW } });

const session = await connect(endpoint.address, { alpn: 'x', verifyPeer: 'manual' });
const stream = session.createBidirectionalStream();
const writer = stream.writer;

// Fill the connection window exactly.
writer.writeSync(new Uint8Array(WINDOW));
// Wait for ack, so nothing is in flight.
while (stream.stats.maxOffsetAcknowledged < WINDOW) await setImmediate();
console.log('window full, canWrite:', writer.canWrite); // false, as expected

// Server reads -> sends MAX_DATA -> window reopens.
serverRead.resolve();
// Wait for the writer to drain, or give up after 1s if it never does.
await writer[Symbol.for('Stream.drainableProtocol')]();

// If the client handles MAX_DATA correctly, this should be true:
assert.ok(writer.canWrite, 'window should have reopened');
process.exit(0);
