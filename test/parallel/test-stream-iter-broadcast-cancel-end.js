// Flags: --experimental-stream-iter
'use strict';

// Broadcast.cancel() closes and stops the writer. If the writer was closing
// with data that not every consumer had received, its end() rejects with the
// cancel reason, or without one with the TypeError that the pending writes
// reject with, rather than resolve with the byte count. Later end() calls
// reject with that value too, and endSync() returns -1.

const common = require('../common');
const assert = require('assert');
const { broadcast } = require('stream/iter');

async function testReason() {
  const { writer, broadcast: bc } = broadcast({ budget: 1 });
  bc.push();
  writer.writeSync('ab');
  const write = writer.write('c');
  const end = writer.end();
  const reason = new Error('cancelled');
  bc.cancel(reason);
  await assert.rejects(write, reason);
  await assert.rejects(end, reason);
  await assert.rejects(writer.end(), reason);
  assert.strictEqual(writer.endSync(), -1);
}

async function testNoReason() {
  const { writer, broadcast: bc } = broadcast({ budget: 1 });
  bc.push();
  writer.writeSync('ab');
  const write = writer.write('c');
  const end = writer.end();
  bc.cancel();
  const error = writer.signal.reason;
  assert.strictEqual(error.name, 'TypeError');
  assert.strictEqual(error.code, 'ERR_INVALID_STATE');
  await assert.rejects(write, (e) => e === error);
  await assert.rejects(end, (e) => e === error);
  await assert.rejects(writer.end(), (e) => e === error);
}

// Only buffered data, no pending write.
async function testBufferedOnly() {
  const { writer, broadcast: bc } = broadcast();
  bc.push();
  writer.writeSync('ab');
  const end = writer.end();
  const reason = new Error('cancelled');
  bc.cancel(reason);
  await assert.rejects(end, reason);
}

// Every consumer has read all of the data, but has not read the end yet:
// all of it was delivered, so end() resolves with the byte count.
async function testAllDelivered() {
  const { writer, broadcast: bc } = broadcast();
  const it = bc.push()[Symbol.asyncIterator]();
  writer.writeSync('ab');
  const end = writer.end();
  assert.strictEqual((await it.next()).done, false);
  bc.cancel(new Error('cancelled'));
  assert.strictEqual(await end, 2);
  // Later calls report that the writer was stopped.
  await assert.rejects(writer.end(), { message: 'cancelled' });
}

Promise.all([
  testReason(),
  testNoReason(),
  testBufferedOnly(),
  testAllDelivered(),
]).then(common.mustCall());
