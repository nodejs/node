// Flags: --experimental-stream-iter
'use strict';

// end() on a broadcast writer with no consumers completes at once only if no
// write is pending. Otherwise the writer is closing, and end() resolves once
// no write is pending and every consumer registered while it is closing,
// including consumers that attach after end() was called, has read past the
// end or detached.

const common = require('../common');
const assert = require('assert');
const { setImmediate } = require('timers/promises');
const { broadcast, text } = require('stream/iter');

function track(promise) {
  const state = { settled: false, value: undefined };
  promise.then(common.mustCall((value) => {
    state.settled = true;
    state.value = value;
  }));
  return state;
}

// No write pending: end() resolves at once, and a later consumer reads the
// buffered data and the end.
async function testNoPendingWrite() {
  const { writer, broadcast: bc } = broadcast({ budget: 4 });
  writer.writeSync('12345678');
  assert.strictEqual(await writer.end(), 8);
  assert.strictEqual(await text(bc.push()), '12345678');
}

// A write is pending: end() and the write wait for a consumer, which drains
// them once it attaches.
async function testPendingWriteLateConsumer() {
  const { writer, broadcast: bc } = broadcast({ budget: 4 });
  writer.writeSync('12345678');
  const write = track(writer.write('abcd'));
  const end = track(writer.end());
  assert.strictEqual(writer.endSync(), -1);
  await setImmediate();
  assert.strictEqual(write.settled, false);
  assert.strictEqual(end.settled, false);

  assert.strictEqual(await text(bc.push()), '12345678abcd');
  await setImmediate();
  assert.strictEqual(write.settled, true);
  assert.strictEqual(end.settled, true);
  assert.strictEqual(end.value, 12);
}

// end() waits for every consumer registered while closing.
async function testWaitsForEveryLateConsumer() {
  const { writer, broadcast: bc } = broadcast({ budget: 4 });
  writer.writeSync('12345678');
  const write = writer.write('abcd');
  const end = track(writer.end());
  const fast = bc.push();
  const slow = bc.push()[Symbol.asyncIterator]();
  const first = await slow.next();
  assert.strictEqual(first.done, false);
  assert.strictEqual(await text(fast), '12345678abcd');
  await write;
  await setImmediate();
  assert.strictEqual(end.settled, false);
  const second = await slow.next();
  assert.strictEqual(second.done, false);
  await setImmediate();
  assert.strictEqual(end.settled, false);
  // Detaching counts as done.
  await slow.return();
  await setImmediate();
  assert.strictEqual(end.settled, true);
  assert.strictEqual(end.value, 12);
}

// A consumer that attaches and detaches before reading does not drain the
// pending write: end() keeps waiting.
async function testDetachBeforeReading() {
  const { writer, broadcast: bc } = broadcast({ budget: 4 });
  writer.writeSync('12345678');
  const write = track(writer.write('abcd'));
  const end = track(writer.end());
  await bc.push()[Symbol.asyncIterator]().return();
  await setImmediate();
  assert.strictEqual(write.settled, false);
  assert.strictEqual(end.settled, false);
  assert.strictEqual(await text(bc.push()), '12345678abcd');
  await setImmediate();
  assert.strictEqual(end.settled, true);
}

(async () => {
  await testNoPendingWrite();
  await testPendingWriteLateConsumer();
  await testWaitsForEveryLateConsumer();
  await testDetachBeforeReading();
})().then(common.mustCall());
