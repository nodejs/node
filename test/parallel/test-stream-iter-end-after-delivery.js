// Flags: --experimental-stream-iter
'use strict';

// Once a consumer has read the final batch of a closing push() writer, it
// stopping (return(), throw(), or a peer's DuplexChannel abort()) closes the
// writer: end() fulfills with the byte count, and writer.signal does not
// abort. If data is left to deliver, end() still rejects.

const common = require('../common');
const assert = require('assert');
const { duplex, push } = require('stream/iter');

async function testBreakAfterFinalBatch() {
  const { writer, readable } = push();
  writer.writeSync('abc');
  const ending = writer.end();
  // eslint-disable-next-line no-unused-vars
  for await (const _ of readable) break;
  assert.strictEqual(await ending, 3);
  assert.strictEqual(writer.signal.aborted, false);
  assert.strictEqual(writer.canWrite, null);
  assert.strictEqual(writer.endSync(), 3);
  assert.strictEqual(await writer.end(), 3);
}

async function testReturnAfterFinalBatch() {
  const { writer, readable } = push();
  writer.writeSync('ab');
  writer.writeSync('cd');
  const ending = writer.end();
  const iterator = readable[Symbol.asyncIterator]();
  const { value } = await iterator.next();
  assert.strictEqual(value.length, 2);
  assert.deepStrictEqual({ ...await iterator.return() },
                         { done: true, value: undefined });
  assert.strictEqual(await ending, 4);
  assert.deepStrictEqual({ ...await iterator.next() },
                         { done: true, value: undefined });
}

async function testThrowAfterFinalBatch() {
  const { writer, readable } = push();
  writer.writeSync('abc');
  const ending = writer.end();
  const iterator = readable[Symbol.asyncIterator]();
  await iterator.next();
  const error = new Error('consumer error');
  await assert.rejects(iterator.throw(error), error);
  assert.strictEqual(await ending, 3);
  assert.strictEqual(writer.signal.aborted, false);
}

async function testEndWithSignalAfterFinalBatch() {
  const { writer, readable } = push();
  writer.writeSync('abc');
  const ending = writer.end({ signal: new AbortController().signal });
  // eslint-disable-next-line no-unused-vars
  for await (const _ of readable) break;
  assert.strictEqual(await ending, 3);
}

async function testAsyncDisposeAfterFinalBatch() {
  const { writer, readable } = push();
  writer.writeSync('abc');
  writer.endSync();
  const disposing = writer[Symbol.asyncDispose]();
  // eslint-disable-next-line no-unused-vars
  for await (const _ of readable) break;
  assert.strictEqual(await disposing, 3);
}

// Data left in the buffer, or waiting for buffer space, is not delivered.
async function testBreakWithBufferedData() {
  const { writer, readable } = push({ budget: 1 });
  writer.writeSync('a');
  const writing = writer.write('b');
  const ending = writer.end();
  // eslint-disable-next-line no-unused-vars
  for await (const _ of readable) break;
  await writing;
  await assert.rejects(ending, {
    name: 'TypeError',
    code: 'ERR_INVALID_STATE',
  });
  assert.strictEqual(writer.signal.aborted, true);
}

async function testBreakWithPendingWrite() {
  const { writer, readable } = push({ budget: 1, backpressure: 'unbounded' });
  writer.writeSync('a');
  const writing = writer.write('b');
  const iterator = readable[Symbol.asyncIterator]();
  await iterator.next();
  await writing;
  // 'b' was promoted into the buffer by the read, and is not read.
  const ending = writer.end();
  await iterator.return();
  await assert.rejects(ending, { code: 'ERR_INVALID_STATE' });
}

// A writer that is still open is errored when the consumer stops, even if
// everything written so far was read.
async function testBreakWhileOpen() {
  const { writer, readable } = push();
  writer.writeSync('abc');
  // eslint-disable-next-line no-unused-vars
  for await (const _ of readable) break;
  assert.strictEqual(writer.signal.aborted, true);
  await assert.rejects(writer.end(), { code: 'ERR_INVALID_STATE' });
}

// Duplex: the peer closing or aborting after reading all of a closing
// writer's data closes that writer.
async function testDuplexPeerCloseAfterFinalBatch() {
  const [a, b] = duplex();
  a.writer.writeSync('xy');
  const ending = a.writer.end();
  const iterator = b.readable[Symbol.asyncIterator]();
  await iterator.next();
  assert.strictEqual(await b.close(), undefined);
  assert.strictEqual(await ending, 2);
  assert.strictEqual(await a.close(), undefined);
}

async function testDuplexPeerAbortAfterFinalBatch() {
  const [a, b] = duplex();
  a.writer.writeSync('xy');
  const ending = a.writer.end();
  const iterator = b.readable[Symbol.asyncIterator]();
  await iterator.next();
  const reason = new Error('aborted');
  await b.abort(reason);
  assert.strictEqual(await ending, 2);
  assert.strictEqual(a.writer.signal.aborted, false);
}

async function testDuplexPeerAbortWithUnreadData() {
  const [a, b] = duplex();
  a.writer.writeSync('xy');
  const ending = a.writer.end();
  const reason = new Error('aborted');
  await b.abort(reason);
  await assert.rejects(ending, reason);
}

Promise.all([
  testBreakAfterFinalBatch(),
  testReturnAfterFinalBatch(),
  testThrowAfterFinalBatch(),
  testEndWithSignalAfterFinalBatch(),
  testAsyncDisposeAfterFinalBatch(),
  testBreakWithBufferedData(),
  testBreakWithPendingWrite(),
  testBreakWhileOpen(),
  testDuplexPeerCloseAfterFinalBatch(),
  testDuplexPeerAbortAfterFinalBatch(),
  testDuplexPeerAbortWithUnreadData(),
]).then(common.mustCall());
