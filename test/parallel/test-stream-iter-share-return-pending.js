// Flags: --experimental-stream-iter
'use strict';

// return() on a Share or Broadcast consumer while next() is pending: the
// pending next() and those queued after it fulfill with the end at once,
// later next() calls report the end, and the cursor is detached at once. A
// pull of the source that a Share consumer was waiting for still completes:
// its result is buffered for the other consumers, and for consumers that
// attach later, even when no consumer remains, unless the share has been
// cancelled by then. An error it reports is stored.

const common = require('../common');
const assert = require('assert');
const { setImmediate } = require('timers/promises');
const { broadcast, share, text } = require('stream/iter');

function assertDone(result, message) {
  assert.deepStrictEqual({ ...result }, { done: true, value: undefined },
                         message);
}

// An async source whose reads wait until settle() is called.
function controlledSource() {
  const reads = [];
  return {
    reads,
    source: {
      [Symbol.asyncIterator]() {
        return {
          next() {
            const { promise, resolve, reject } = Promise.withResolvers();
            reads.push({ resolve, reject });
            return promise;
          },
          async return() { return { done: true }; },
        };
      },
    },
  };
}

function settle(reads, value) {
  reads.shift().resolve(value === undefined ?
    { done: true, value: undefined } :
    { done: false, value: [new TextEncoder().encode(value)] });
}

// Share pull() without transforms, with a source that never settles.
async function testShareReturnPending() {
  const { reads, source } = controlledSource();
  const sh = share(source);
  const iterator = sh.pull()[Symbol.asyncIterator]();
  const first = iterator.next();
  const second = iterator.next();
  await setImmediate();
  assert.strictEqual(reads.length, 1);
  assert.strictEqual(sh.consumerCount, 1);
  const returned = iterator.return();
  assert.strictEqual(sh.consumerCount, 0);
  assertDone(await first);
  assertDone(await second);
  assertDone(await returned);
  assertDone(await iterator.next());
}

// The upstream pull completes for the other consumer.
async function testShareInFlightForOthers() {
  const { reads, source } = controlledSource();
  const sh = share(source);
  const leaving = sh.pull()[Symbol.asyncIterator]();
  const staying = sh.pull()[Symbol.asyncIterator]();
  const leavingNext = leaving.next();
  const stayingNext = staying.next();
  await setImmediate();
  assert.strictEqual(reads.length, 1);
  await leaving.return();
  assertDone(await leavingNext);
  assert.strictEqual(sh.consumerCount, 1);
  settle(reads, 'a');
  const result = await stayingNext;
  assert.strictEqual(new TextDecoder().decode(result.value[0]), 'a');
  const end = staying.next();
  await setImmediate();
  settle(reads);
  assertDone(await end);
}

// No consumer remains when the upstream pull completes: its result is still
// buffered, for consumers that attach later.
async function testShareInFlightKeptForLateConsumers() {
  const { reads, source } = controlledSource();
  const sh = share(source);
  const iterator = sh.pull()[Symbol.asyncIterator]();
  const pending = iterator.next();
  await setImmediate();
  await iterator.return();
  assertDone(await pending);
  assert.strictEqual(sh.consumerCount, 0);
  settle(reads, 'kept');
  await setImmediate();
  const late = sh.pull();
  const read = text(late);
  await setImmediate();
  settle(reads);
  assert.strictEqual(await read, 'kept');
}

// The share is cancelled before the upstream pull completes: its result is
// discarded.
async function testShareInFlightDiscardedAfterCancel() {
  const { reads, source } = controlledSource();
  const sh = share(source);
  const iterator = sh.pull()[Symbol.asyncIterator]();
  const pending = iterator.next();
  await setImmediate();
  await iterator.return();
  assertDone(await pending);
  sh.cancel();
  settle(reads, 'dropped');
  await setImmediate();
  assertDone(await sh.pull()[Symbol.asyncIterator]().next());
}

// An error from the upstream pull is stored.
async function testShareInFlightErrorStored() {
  const { reads, source } = controlledSource();
  const sh = share(source);
  const iterator = sh.pull()[Symbol.asyncIterator]();
  const pending = iterator.next();
  await setImmediate();
  await iterator.return();
  assertDone(await pending);
  const error = new Error('upstream');
  reads.shift().reject(error);
  await setImmediate();
  await assert.rejects(sh.pull()[Symbol.asyncIterator]().next(), error);
}

// Broadcast push() without transforms.
async function testBroadcastReturnPending() {
  const { writer, broadcast: bc } = broadcast();
  const iterator = bc.push()[Symbol.asyncIterator]();
  const first = iterator.next();
  const second = iterator.next();
  const returned = iterator.return();
  assert.strictEqual(bc.consumerCount, 0);
  assertDone(await first);
  assertDone(await second);
  assertDone(await returned);
  assertDone(await iterator.next());
  // The writer stays open for other consumers.
  assert.strictEqual(writer.canWrite, true);
}

(async () => {
  await testShareReturnPending();
  await testShareInFlightForOthers();
  await testShareInFlightKeptForLateConsumers();
  await testShareInFlightDiscardedAfterCancel();
  await testShareInFlightErrorStored();
  await testBroadcastReturnPending();
})().then(common.mustCall());
