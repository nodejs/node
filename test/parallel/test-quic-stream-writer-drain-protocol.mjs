// Flags: --experimental-quic --experimental-stream-iter --no-warnings

// Test: the drainable protocol of a QUIC stream writer, through ondrain(),
// behaves as for a push() writer:
// - with capacity, it returns a promise resolved with true;
// - without capacity, it returns a promise that resolves with true once
//   the stream has capacity again, with false if end() is called first,
//   and rejects if the writer fails first;
// - once the writer is closing, closed or errored (canWrite is null), it
//   returns null.

import { hasQuic, skip, mustCall } from '../common/index.mjs';
import assert from 'node:assert';

if (!hasQuic) {
  skip('QUIC is not enabled');
}

const { listen, connect } = await import('../common/quic.mjs');
const { bytes, ondrain } = await import('stream/iter');

const budget = 1024;
const chunk = new Uint8Array(budget);

const serverEndpoint = await listen(mustCall((serverSession) => {
  // The server reads every stream, so that the client streams drain.
  serverSession.onstream = (stream) => {
    bytes(stream).catch(() => {});
    stream.closed.catch(() => {});
  };
}));

const clientSession = await connect(serverEndpoint.address);
await clientSession.opened;

function createWriter() {
  const stream = clientSession.createBidirectionalStream({ budget });
  stream.closed.catch(() => {});
  return { stream, writer: stream.writer };
}

// Write until the writer has no capacity. Returns the bytes written.
function fill(writer) {
  let written = 0;
  while (writer.canWrite) {
    assert.strictEqual(writer.writeSync(chunk), true);
    written += chunk.byteLength;
  }
  assert.strictEqual(writer.canWrite, false);
  return written;
}

// With capacity: a promise resolved with true.
{
  const { writer } = createWriter();
  assert.strictEqual(writer.canWrite, true);
  const drain = ondrain(writer);
  assert.ok(drain instanceof Promise);
  assert.strictEqual(await drain, true);
  await writer.end();
}

// Without capacity: resolves with true once the stream has capacity again.
{
  const { writer } = createWriter();
  fill(writer);
  const drain = ondrain(writer);
  assert.ok(drain instanceof Promise);
  assert.strictEqual(await drain, true);
  assert.strictEqual(writer.canWrite, true);
  await writer.end();
}

// end() while waiting: resolves with false, and the writer then returns
// null. end() itself completes once the data is sent.
{
  const { writer } = createWriter();
  const written = fill(writer);
  const drain = ondrain(writer);
  assert.ok(drain instanceof Promise);
  const ended = writer.end();
  assert.strictEqual(ondrain(writer), null);
  assert.strictEqual(await drain, false);
  assert.strictEqual(await ended, written);
  assert.strictEqual(ondrain(writer), null);
}

// fail() while waiting: rejects with the reason, and the writer then
// returns null.
{
  const { writer } = createWriter();
  fill(writer);
  const drain = ondrain(writer);
  assert.ok(drain instanceof Promise);
  const reason = new Error('failed');
  writer.fail(reason);
  await assert.rejects(drain, (error) => error === reason);
  assert.strictEqual(writer.canWrite, null);
  assert.strictEqual(ondrain(writer), null);
}

// endSync() with capacity: the writer then returns null.
{
  const { writer } = createWriter();
  writer.writeSync('x');
  assert.strictEqual(writer.endSync(), 1);
  assert.strictEqual(writer.canWrite, null);
  assert.strictEqual(ondrain(writer), null);
}

await clientSession.close();
await serverEndpoint.close();
