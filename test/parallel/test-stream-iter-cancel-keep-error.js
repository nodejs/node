// Flags: --experimental-stream-iter
'use strict';

// A cancel() without a reason (or undefined, or Symbol.dispose) after the
// broadcast writer failed, or after the share's source errored, does not turn
// the error into a clean end: consumers read the data still buffered for
// them, then reject with the stored error, and consumers created after the
// cancel() reject with it too. Consumers that keep the error stay registered
// until their pulls reject.

const common = require('../common');
const assert = require('assert');
const { broadcast, share, shareSync } = require('stream/iter');

const decoder = new TextDecoder();

const cancels = {
  'cancel()': (target) => target.cancel(),
  'cancel(undefined)': (target) => target.cancel(undefined),
  'Symbol.dispose': (target) => target[Symbol.dispose](),
};

async function testBroadcast(name, cancel) {
  const { writer, broadcast: bc } = broadcast();
  const consumer = bc.push()[Symbol.asyncIterator]();
  const transformed = bc.push((chunks) => chunks)[Symbol.asyncIterator]();
  writer.writeSync('buffered');
  const error = new Error('failed');
  writer.fail(error);
  cancel(bc);
  assert.strictEqual(bc.consumerCount, 2, name);

  for (const iterator of [consumer, transformed]) {
    const first = await iterator.next();
    assert.strictEqual(decoder.decode(first.value[0]), 'buffered', name);
    await assert.rejects(iterator.next(), error, name);
  }
  assert.strictEqual(bc.consumerCount, 0, name);

  const late = bc.push(common.mustNotCall())[Symbol.asyncIterator]();
  await assert.rejects(late.next(), error, name);
  await assert.rejects(bc.push()[Symbol.asyncIterator]().next(), error, name);
}

async function testShare(name, cancel) {
  const error = new Error('source failed');
  async function* source() {
    yield 'buffered';
    throw error;
  }
  const sh = share(source());
  const fast = sh.pull()[Symbol.asyncIterator]();
  const slow = sh.pull()[Symbol.asyncIterator]();
  const first = await fast.next();
  assert.strictEqual(decoder.decode(first.value[0]), 'buffered', name);
  await assert.rejects(fast.next(), error, name);
  cancel(sh);
  assert.strictEqual(sh.consumerCount, 1, name);

  const buffered = await slow.next();
  assert.strictEqual(decoder.decode(buffered.value[0]), 'buffered', name);
  await assert.rejects(slow.next(), error, name);
  assert.strictEqual(sh.consumerCount, 0, name);

  const late = sh.pull(common.mustNotCall())[Symbol.asyncIterator]();
  await assert.rejects(late.next(), error, name);
  await assert.rejects(sh.pull()[Symbol.asyncIterator]().next(), error, name);
}

function testShareSync(name, cancel) {
  const error = new Error('source failed');
  function* source() {
    yield 'a';
    throw error;
  }
  const sh = shareSync(source());
  const first = sh.pull()[Symbol.iterator]();
  const second = sh.pull()[Symbol.iterator]();
  first.next();
  assert.throws(() => first.next(), error, name);
  cancel(sh);
  // The data buffered for the consumer is read before the error.
  assert.strictEqual(second.next().done, false, name);
  assert.throws(() => second.next(), error, name);

  const late = sh.pull(common.mustNotCall())[Symbol.iterator]();
  assert.throws(() => late.next(), error, name);
  assert.throws(() => sh.pull()[Symbol.iterator]().next(), error, name);
}

// A cancel() with a reason replaces the stored error.
async function testReasonReplacesError() {
  const { writer, broadcast: bc } = broadcast();
  const consumer = bc.push()[Symbol.asyncIterator]();
  writer.writeSync('buffered');
  writer.fail(new Error('failed'));
  const reason = new Error('cancelled');
  bc.cancel(reason);
  await assert.rejects(consumer.next(), reason);
  await assert.rejects(bc.push()[Symbol.asyncIterator]().next(), reason);
}

(async () => {
  for (const [name, cancel] of Object.entries(cancels)) {
    await testBroadcast(name, cancel);
    await testShare(name, cancel);
    testShareSync(name, cancel);
  }
  await testReasonReplacesError();
})().then(common.mustCall());
