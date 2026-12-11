// Flags: --experimental-quic --experimental-stream-iter --no-warnings

import { hasQuic, mustCall, skip } from '../common/index.mjs';
import assert from 'node:assert/strict';

if (!hasQuic) {
  skip('QUIC is not enabled');
}

const { listen, connect } = await import('../common/quic.mjs');
const { dump, text } = await import('node:stream/iter');

const sources = [
  ['promise', () => Promise.resolve('promise')],
  ['sync iterable', () => ['sync ', 'iterable']],
  ['async iterable', async function*() {
    yield 'async ';
    yield 'iterable';
  }],
  ['', () => Promise.resolve(null)],
];

const expected = [];
for (const direction of ['bidi', 'uni']) {
  for (const [message] of sources) {
    expected.push([direction, message]);
  }
}

const received = [];
const allReceived = Promise.withResolvers();
const serverEndpoint = await listen(mustCall((serverSession) => {
  serverSession.onstream = mustCall(async (stream) => {
    const { direction } = stream;
    const message = await text(stream);
    received.push([direction, message]);
    if (direction === 'bidi') {
      stream.writer.endSync();
    }
    if (received.length === expected.length) {
      serverSession.close();
      allReceived.resolve();
    }
  }, expected.length);
}));

const clientSession = await connect(serverEndpoint.address);
await clientSession.opened;

for (const method of ['createBidirectionalStream', 'createUnidirectionalStream']) {
  for (const [, source] of sources) {
    const stream = clientSession[method]({ body: source() });
    assert.throws(() => stream.writer, { code: 'ERR_INVALID_STATE' });
    if (stream.direction === 'bidi') {
      await dump(stream);
    }
    await stream.closed;
  }
}

await allReceived.promise;
await clientSession.close();
await serverEndpoint.close();
assert.deepStrictEqual(received.sort(), expected.sort());
