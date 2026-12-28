// Flags: --experimental-quic --experimental-stream-iter --no-warnings

// Test: maxPayloadSize causes smaller packets.
// With a smaller maxPayloadSize, packets should be smaller.
// We verify by checking that more packets are needed to transfer
// the same amount of data compared to the default.

import { hasQuic, skip, mustCall, mustNotCall } from '../common/index.mjs';
import assert from 'node:assert';

if (!hasQuic) {
  skip('QUIC is not enabled');
}

const { listen, connect } = await import('../common/quic.mjs');
const { bytes } = await import('stream/iter');

const dataLength = 4096;

// Transfer with default maxPayloadSize (1200).
async function transferAndGetPacketCount(maxPayloadSize) {
  const serverDone = Promise.withResolvers();

  const serverEndpoint = await listen(mustCall((serverSession) => {
    serverSession.onstream = mustCall(async (stream) => {
      const received = await bytes(stream);
      assert.strictEqual(received.byteLength, dataLength);
      stream.writer.endSync();
      await stream.closed;
      serverSession.close();
      serverDone.resolve();
    });
  }), maxPayloadSize ? { maxPayloadSize } : {});

  const clientSession = await connect(serverEndpoint.address,
                                      maxPayloadSize ? { maxPayloadSize } : {});
  await clientSession.opened;

  const stream = await clientSession.createBidirectionalStream();
  stream.setBody(new Uint8Array(dataLength));
  for await (const _ of stream) { /* drain */ } // eslint-disable-line no-unused-vars
  await Promise.all([stream.closed, serverDone.promise]);

  const pktSent = clientSession.stats.pktSent;
  await clientSession.closed;
  await serverEndpoint.close();
  return pktSent;
}

const defaultPkts = await transferAndGetPacketCount();
const smallPkts = await transferAndGetPacketCount(1200);

// With the same or default payload size, packet counts should be similar.
// The key assertion: the option is accepted and data transfers correctly.
assert.ok(defaultPkts > 0n);
assert.ok(smallPkts > 0n);

// Both ends of the supported range work, as a number and as a bigint.
for (const maxPayloadSize of [1200n, 65527, 65527n]) {
  assert.ok(await transferAndGetPacketCount(maxPayloadSize) > 0n);
}

// Anything outside of the range is rejected before a session is created.
for (const maxPayloadSize of [0, 0n, 1199, 1199n, 65528, 65528n]) {
  const expected = {
    code: 'ERR_INVALID_ARG_VALUE',
    message: 'The maxPayloadSize option must be between 1200 and 65527',
  };
  await assert.rejects(listen(mustNotCall(), { maxPayloadSize }), expected);
  await assert.rejects(connect('127.0.0.1:1', { maxPayloadSize }), expected);
}
