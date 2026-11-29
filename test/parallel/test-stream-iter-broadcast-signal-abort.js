// Flags: --experimental-stream-iter
'use strict';

// Aborting the signal of broadcast() fails the writer, then cancels the
// broadcast, both with the abort reason.

const common = require('../common');
const assert = require('assert');
const { broadcast } = require('stream/iter');

async function testAbortFailsWriter() {
  const ac = new AbortController();
  const reason = new Error('aborted');
  const { writer, broadcast: bc } = broadcast({ signal: ac.signal, budget: 1 });
  // A consumer waiting for data, and a slow one holding the buffer.
  const fast = bc.push()[Symbol.asyncIterator]();
  const slow = bc.push()[Symbol.asyncIterator]();

  assert.strictEqual(writer.writeSync('a'), true);
  assert.strictEqual((await fast.next()).done, false);
  const pendingRead = assert.rejects(fast.next(), reason);
  // The buffer is full: this write waits.
  assert.strictEqual(writer.canWrite, false);
  const pendingWrite = assert.rejects(writer.write('b'), reason);
  const drain = assert.rejects(
    writer[Symbol.for('Stream.drainableProtocol')](), reason);

  ac.abort(reason);

  await pendingRead;
  await pendingWrite;
  await drain;
  // The data still buffered is not delivered after the abort.
  await assert.rejects(slow.next(), reason);
  // The writer is errored, not closed.
  assert.strictEqual(writer.canWrite, null);
  await assert.rejects(writer.write('d'), reason);
  await assert.rejects(writer.writev(['d']), reason);
  assert.strictEqual(writer.writeSync('d'), false);
  assert.strictEqual(writer.writevSync(['d']), false);
  await assert.rejects(writer.end(), reason);
  assert.strictEqual(writer.endSync(), -1);
  // Consumers created afterwards are already errored.
  assert.strictEqual(bc.consumerCount, 0);
  await assert.rejects(bc.push()[Symbol.asyncIterator]().next(), reason);
  assert.strictEqual(bc.consumerCount, 0);
}

async function testAbortRejectsPendingEnd() {
  const ac = new AbortController();
  const reason = new Error('aborted');
  const { writer, broadcast: bc } = broadcast({ signal: ac.signal });
  const iterator = bc.push()[Symbol.asyncIterator]();
  writer.writeSync('a');
  // The consumer has not read the data yet: end() waits for it.
  const ended = assert.rejects(writer.end(), reason);
  ac.abort(reason);
  await ended;
  await assert.rejects(iterator.next(), reason);
}

async function testPreAborted() {
  const reason = new Error('pre-aborted');
  const { writer, broadcast: bc } =
    broadcast({ signal: AbortSignal.abort(reason) });
  assert.strictEqual(writer.canWrite, null);
  await assert.rejects(writer.write('a'), reason);
  assert.strictEqual(writer.writeSync('a'), false);
  await assert.rejects(writer.end(), reason);
  await assert.rejects(bc.push()[Symbol.asyncIterator]().next(), reason);
  assert.strictEqual(bc.consumerCount, 0);
}

async function testAbortAfterCancelHasNoEffect() {
  const ac = new AbortController();
  const { writer, broadcast: bc } = broadcast({ signal: ac.signal });
  bc.cancel();
  ac.abort(new Error('ignored'));
  // The writer was closed by cancel(): end() rejects with the reason it
  // stopped, not the abort reason.
  assert.strictEqual(writer.canWrite, null);
  await assert.rejects(writer.end(), writer.signal.reason);
  assert.strictEqual(writer.signal.reason.code, 'ERR_INVALID_STATE');
  const result = await bc.push()[Symbol.asyncIterator]().next();
  assert.strictEqual(result.done, true);
  assert.strictEqual(result.value, undefined);
}

Promise.all([
  testAbortFailsWriter(),
  testAbortRejectsPendingEnd(),
  testPreAborted(),
  testAbortAfterCancelHasNoEffect(),
]).then(common.mustCall());
