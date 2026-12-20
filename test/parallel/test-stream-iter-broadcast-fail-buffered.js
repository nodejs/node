// Flags: --experimental-stream-iter
'use strict';

// After a broadcast() writer is failed (without cancelling the broadcast),
// each consumer reads the entries still buffered for it, then rejects with
// the error. A consumer waiting for data rejects at once. Consumers added
// later do the same while the data is still buffered.

const common = require('../common');
const assert = require('assert');
const { broadcast } = require('stream/iter');

const decoder = new TextDecoder();

async function read(iterator) {
  try {
    const result = await iterator.next();
    return result.done ? 'done' : decoder.decode(result.value[0]);
  } catch (error) {
    return `error: ${error.message}`;
  }
}

async function testBufferedThenError() {
  const { writer, broadcast: channel } = broadcast();
  const c1 = channel.push()[Symbol.asyncIterator]();
  const c2 = channel.push()[Symbol.asyncIterator]();
  writer.writeSync('a');
  writer.writeSync('b');
  assert.strictEqual(await read(c2), 'a');
  writer.fail(new Error('failed'));
  // The consumers are detached once they have read the error.
  assert.strictEqual(channel.consumerCount, 2);

  // Added after fail(): reads from the oldest buffered entry.
  const late = channel.push()[Symbol.asyncIterator]();
  assert.strictEqual(channel.consumerCount, 3);

  assert.strictEqual(await read(c1), 'a');
  assert.strictEqual(await read(c1), 'b');
  assert.strictEqual(await read(c1), 'error: failed');
  assert.strictEqual(await read(c1), 'error: failed');
  assert.strictEqual(await read(c2), 'b');
  assert.strictEqual(await read(c2), 'error: failed');
  assert.strictEqual(await read(late), 'a');
  assert.strictEqual(await read(late), 'b');
  assert.strictEqual(await read(late), 'error: failed');
  assert.strictEqual(channel.consumerCount, 0);

  // Once no consumer holds the data, a new consumer only sees the error.
  assert.strictEqual(await read(channel.push()[Symbol.asyncIterator]()),
                     'error: failed');
}

async function testWaitingConsumerRejects() {
  const { writer, broadcast: channel } = broadcast();
  const waiting = channel.push()[Symbol.asyncIterator]();
  const reading = channel.push()[Symbol.asyncIterator]();
  writer.writeSync('a');
  assert.strictEqual(await read(waiting), 'a');
  const pending = [read(waiting), read(waiting)];
  writer.fail(new Error('failed'));
  // The waiting consumer had nothing left to read: it is detached.
  assert.strictEqual(channel.consumerCount, 1);
  assert.deepStrictEqual(await Promise.all(pending),
                         ['error: failed', 'error: failed']);
  assert.strictEqual(await read(reading), 'a');
  assert.strictEqual(await read(reading), 'error: failed');
}

// A consumer that stops after fail() releases the buffered data.
async function testReturnAfterFail() {
  const { writer, broadcast: channel } = broadcast();
  const consumer = channel.push()[Symbol.asyncIterator]();
  writer.writeSync('a');
  writer.fail(new Error('failed'));
  await consumer.return();
  assert.strictEqual(channel.consumerCount, 0);
  assert.strictEqual(await read(consumer), 'done');
}

// Aborting the factory signal later cancels the broadcast: consumers that
// have not read their data reject with the abort reason.
async function testSignalAfterFail() {
  const controller = new AbortController();
  const { writer, broadcast: channel } = broadcast({
    signal: controller.signal,
  });
  const consumer = channel.push()[Symbol.asyncIterator]();
  writer.writeSync('a');
  writer.fail(new Error('failed'));
  controller.abort(new Error('aborted'));
  assert.strictEqual(await read(consumer), 'error: aborted');
}

Promise.all([
  testBufferedThenError(),
  testWaitingConsumerRejects(),
  testReturnAfterFail(),
  testSignalAfterFail(),
]).then(common.mustCall());
