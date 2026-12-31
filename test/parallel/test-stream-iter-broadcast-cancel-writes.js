// Flags: --experimental-stream-iter
'use strict';

// Broadcast cancel() and the writer: pending writes reject with the cancel
// reason, or without one with a TypeError, which is also writer.signal's
// abort reason. The writer is stopped last, once the consumers and the
// writer are settled. Pending writes are not written once the broadcast is
// cancelled, even if the consumers detaching frees budget.

const common = require('../common');
const assert = require('assert');
const { broadcast, ondrain } = require('stream/iter');

async function testReasonless() {
  const { writer, broadcast: bc } = broadcast({ budget: 4 });
  bc.push();
  writer.writeSync('1234');
  const write = writer.write('abcd');
  bc.cancel();
  let error;
  await assert.rejects(write, (e) => {
    error = e;
    return true;
  });
  assert.strictEqual(error.name, 'TypeError');
  assert.strictEqual(error.code, 'ERR_INVALID_STATE');
  assert.strictEqual(writer.signal.aborted, true);
  assert.strictEqual(writer.signal.reason, error);
}

// writer.signal created before the cancel.
async function testReasonlessSignalFirst() {
  const { writer, broadcast: bc } = broadcast({ budget: 4 });
  const { signal } = writer;
  writer.writeSync('1234');
  const write = writer.write('abcd');
  bc.cancel(undefined);
  await assert.rejects(write, (error) => error === signal.reason);
  assert.strictEqual(signal.reason.name, 'TypeError');
}

async function testWithReason() {
  for (const reason of [new Error('cancelled'), null, 0, 'reason']) {
    const { writer, broadcast: bc } = broadcast({ budget: 4 });
    writer.writeSync('1234');
    const write = writer.write('abcd');
    bc.cancel(reason);
    await assert.rejects(write, (error) => error === reason);
    assert.strictEqual(writer.signal.reason, reason);
  }
}

// The writer is stopped last: its abort listeners see the consumers detached
// and the writer closed. The pending write is not written, though the
// holding consumer detaching frees the budget.
async function testStopLastAndNoPromotion() {
  const { writer, broadcast: bc } = broadcast({
    budget: 4,
    backpressure: 'unbounded',
  });
  const waiting = bc.push()[Symbol.asyncIterator]();
  const holding = bc.push()[Symbol.asyncIterator]();
  writer.writeSync('1234');
  await waiting.next();
  const read = waiting.next();
  const write = writer.write('abcd');
  const drain = ondrain(writer);
  const end = writer.end();
  writer.signal.addEventListener('abort', common.mustCall(() => {
    assert.strictEqual(bc.consumerCount, 0);
    assert.strictEqual(writer.canWrite, null);
  }));
  bc.cancel();
  assert.strictEqual((await read).done, true);
  await assert.rejects(write, { name: 'TypeError' });
  assert.strictEqual(await drain, false);
  // The pending write was not delivered: end() rejects as it does.
  await assert.rejects(end, writer.signal.reason);
  assert.strictEqual((await holding.next()).done, true);
}

(async () => {
  await testReasonless();
  await testReasonlessSignalFirst();
  await testWithReason();
  await testStopLastAndNoPromotion();
})().then(common.mustCall());
