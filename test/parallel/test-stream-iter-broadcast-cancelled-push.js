// Flags: --experimental-stream-iter
'use strict';

// After Broadcast.cancel(), push() returns a consumer that is not registered
// and is already finished, and the buffered data is discarded.

const common = require('../common');
const assert = require('assert');
const { broadcast } = require('stream/iter');

async function testCancelWithoutReason() {
  const { writer, broadcast: bc } = broadcast();
  writer.writeSync('buffered');
  bc.cancel();
  const transform = common.mustNotCall();
  for (const consumer of [bc.push(), bc.push(transform),
                          bc.push(transform, { signal: AbortSignal.abort() })]) {
    assert.strictEqual(bc.consumerCount, 0);
    const result = await consumer[Symbol.asyncIterator]().next();
    assert.strictEqual(result.done, true);
    assert.strictEqual(result.value, undefined);
  }
  assert.strictEqual(bc.consumerCount, 0);
}

async function testCancelWithReason() {
  const reason = new Error('cancelled');
  const { writer, broadcast: bc } = broadcast();
  writer.writeSync('buffered');
  bc.cancel(reason);
  const consumer = bc.push(common.mustNotCall());
  assert.strictEqual(bc.consumerCount, 0);
  await assert.rejects(consumer[Symbol.asyncIterator]().next(), reason);
  assert.strictEqual(bc.consumerCount, 0);
  // An undefined reason is treated as no reason.
  const { broadcast: bc2 } = broadcast();
  bc2.cancel(undefined);
  assert.deepStrictEqual({ ...await bc2.push()[Symbol.asyncIterator]().next() },
                         { done: true, value: undefined });
}

async function testCancelDiscardsBuffer() {
  const { writer, broadcast: bc } = broadcast({ budget: 4 });
  writer.writeSync('abcd');
  assert.strictEqual(writer.canWrite, false);
  bc.cancel();
  // The writer was closed and stopped: end() rejects with the stop reason.
  assert.strictEqual(writer.canWrite, null);
  await assert.rejects(writer.end(), writer.signal.reason);
  assert.strictEqual(writer.endSync(), -1);
  for await (const batch of bc.push()) {
    assert.fail(`unexpected ${batch}`);
  }
}

Promise.all([
  testCancelWithoutReason(),
  testCancelWithReason(),
  testCancelDiscardsBuffer(),
]).then(common.mustCall());
