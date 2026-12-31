// Flags: --experimental-quic --experimental-stream-iter --no-warnings

// Test: stream writer.fail() with no reason (or undefined, or through
// Symbol.dispose) fails the writer with an AbortError: later writes and
// end() reject with that same error. The peer still receives RESET_STREAM
// with the session's internalErrorCode (0x1 for the non-h3 test ALPN).
// Explicit falsy reasons are kept as given.

import { hasQuic, skip, mustCall } from '../common/index.mjs';
import assert from 'node:assert';

if (!hasQuic) {
  skip('QUIC is not enabled');
}

const { listen, connect } = await import('../common/quic.mjs');

const failures = [
  (writer) => writer.fail(),
  (writer) => writer.fail(undefined),
  (writer) => writer[Symbol.dispose](),
];
const falsyReasons = [null, 0, ''];
const expectedResets = failures.length + falsyReasons.length;

let resets = 0;
const allReset = Promise.withResolvers();

const serverEndpoint = await listen(mustCall((serverSession) => {
  serverSession.onstream = mustCall(async (stream) => {
    // Attached synchronously so that the reset finds it.
    stream.onreset = mustCall((err) => {
      assert.strictEqual(err.code, 'ERR_QUIC_APPLICATION_ERROR');
      assert.strictEqual(err.errorCode, 0x1n);
      if (++resets === expectedResets) allReset.resolve();
    });
    await assert.rejects(stream.closed, {
      code: 'ERR_QUIC_APPLICATION_ERROR',
    });
  }, expectedResets);
}));

const clientSession = await connect(serverEndpoint.address, {
  verifyPeer: 'manual',
});
await clientSession.opened;

for (const failWith of failures) {
  const stream = clientSession.createBidirectionalStream();
  const writer = stream.writer;
  // Make sure the server-side stream exists before the reset arrives.
  writer.writeSync('x');
  failWith(writer);

  let failure;
  await assert.rejects(writer.write('more'), (error) => {
    failure = error;
    return error.name === 'AbortError';
  });
  await assert.rejects(writer.writev(['more']), (error) => error === failure);
  await assert.rejects(writer.end(), (error) => error === failure);
  assert.strictEqual(writer.writeSync('more'), false);
  assert.strictEqual(writer.endSync(), -1);
  // Failing again does not change the error.
  writer.fail(new Error('later'));
  await assert.rejects(writer.write('more'), (error) => error === failure);
}

for (const reason of falsyReasons) {
  const stream = clientSession.createBidirectionalStream();
  const writer = stream.writer;
  writer.writeSync('y');
  writer.fail(reason);
  await assert.rejects(writer.write('more'), (error) => error === reason);
  await assert.rejects(writer.end(), (error) => error === reason);
}

await allReset.promise;

await clientSession.close();
await serverEndpoint.close();
