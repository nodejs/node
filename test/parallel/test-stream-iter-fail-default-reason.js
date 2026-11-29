// Flags: --experimental-stream-iter
'use strict';

// writer.fail() with no reason, or an undefined one, fails a push(),
// broadcast() or duplex() writer with an AbortError DOMException: later
// writes, end(), consumers, writer.signal and pipeToSync() all see that
// same error. Symbol.dispose and Symbol.asyncDispose of an open writer call
// fail() with no reason.

const common = require('../common');
const assert = require('assert');
const {
  broadcast,
  duplex,
  pipeToSync,
  push,
} = require('stream/iter');

function assertAbortError(error) {
  assert.ok(error instanceof DOMException);
  assert.strictEqual(error.name, 'AbortError');
  assert.strictEqual(error.message, 'This operation was aborted');
}

const failures = {
  'fail()': (writer) => writer.fail(),
  'fail(undefined)': (writer) => writer.fail(undefined),
  'Symbol.dispose': (writer) => writer[Symbol.dispose](),
  'Symbol.asyncDispose': (writer) => writer[Symbol.asyncDispose](),
};

async function assertFailedWith(writer, error) {
  assertAbortError(error);
  assert.strictEqual(writer.canWrite, null);
  assert.strictEqual(writer.signal.aborted, true);
  assert.strictEqual(writer.signal.reason, error);
  await assert.rejects(writer.write('x'), (e) => e === error);
  await assert.rejects(writer.writev(['x']), (e) => e === error);
  await assert.rejects(writer.end(), (e) => e === error);
  assert.strictEqual(writer.writeSync('x'), false);
  assert.strictEqual(writer.endSync(), -1);
  // A later fail() does not replace the error.
  writer.fail(new Error('later'));
  assert.strictEqual(writer.signal.reason, error);
}

async function testPush() {
  for (const name in failures) {
    const { writer, readable } = push();
    const iterator = readable[Symbol.asyncIterator]();
    const pending = iterator.next();
    // Read writer.signal first, so that it is aborted by fail() rather than
    // created already aborted.
    const { signal } = writer;
    await failures[name](writer);
    const error = signal.reason;
    await assert.rejects(pending, (e) => e === error, name);
    await assertFailedWith(writer, error);
  }
}

async function testPushBufferedDataThenError() {
  const { writer, readable } = push();
  writer.writeSync('a');
  writer.fail();
  const iterator = readable[Symbol.asyncIterator]();
  const error = writer.signal.reason;
  assertAbortError(error);
  // The data written before fail() is read first.
  assert.strictEqual((await iterator.next()).done, false);
  await assert.rejects(iterator.next(), (e) => e === error);
}

async function testPushPendingWriteAndEnd() {
  const { writer } = push({ budget: 1 });
  writer.writeSync('a');
  const writing = writer.write('b');
  const ending = writer.end();
  writer.fail();
  const error = writer.signal.reason;
  assertAbortError(error);
  await assert.rejects(writing, (e) => e === error);
  await assert.rejects(ending, (e) => e === error);
}

async function testBroadcast() {
  for (const name in failures) {
    const { writer, broadcast: channel } = broadcast();
    const iterator = channel.push()[Symbol.asyncIterator]();
    const pending = iterator.next();
    const { signal } = writer;
    await failures[name](writer);
    const error = signal.reason;
    await assert.rejects(pending, (e) => e === error, name);
    // A consumer added later sees the same error.
    await assert.rejects(channel.push()[Symbol.asyncIterator]().next(),
                         (e) => e === error, name);
    await assertFailedWith(writer, error);
  }
}

async function testDuplex() {
  for (const name in failures) {
    const [a, b] = duplex();
    const pending = b.readable[Symbol.asyncIterator]().next();
    const { signal } = a.writer;
    await failures[name](a.writer);
    const error = signal.reason;
    await assert.rejects(pending, (e) => e === error, name);
    await assertFailedWith(a.writer, error);
  }
}

// The error is created by fail(), not shared between writers.
function testDistinctErrors() {
  const first = push().writer;
  const second = push().writer;
  first.fail();
  second.fail();
  assert.notStrictEqual(first.signal.reason, second.signal.reason);
}

// pipeToSync() to a writer failed without a reason throws its error.
function testPipeToSync() {
  for (const make of [() => push().writer, () => broadcast().writer]) {
    const writer = make();
    writer.fail();
    const error = writer.signal.reason;
    assertAbortError(error);
    assert.throws(() => pipeToSync(['data'], writer), (e) => e === error);
  }
}

// An explicit reason, including other falsy values, is kept as it is.
async function testExplicitReasons() {
  for (const reason of [null, false, 0, '']) {
    const { writer, readable } = push();
    writer.fail(reason);
    assert.strictEqual(writer.signal.reason, reason);
    await assert.rejects(readable[Symbol.asyncIterator]().next(),
                         (e) => e === reason);
  }
}

// Disposing a closed writer, or async disposing a closing one, does not fail
// it.
async function testDisposeClosedWriter() {
  const closed = push().writer;
  assert.strictEqual(closed.endSync(), 0);
  closed[Symbol.dispose]();
  await closed[Symbol.asyncDispose]();
  assert.strictEqual(closed.signal.aborted, false);

  const { writer, readable } = push();
  writer.writeSync('a');
  writer.endSync();
  const disposing = writer[Symbol.asyncDispose]();
  const chunks = [];
  for await (const batch of readable) chunks.push(...batch);
  assert.strictEqual(chunks.length, 1);
  assert.strictEqual(await disposing, 1);
  assert.strictEqual(writer.signal.aborted, false);
}

Promise.all([
  testPush(),
  testPushBufferedDataThenError(),
  testPushPendingWriteAndEnd(),
  testBroadcast(),
  testDuplex(),
  testDistinctErrors(),
  testPipeToSync(),
  testExplicitReasons(),
  testDisposeClosedWriter(),
]).then(common.mustCall());
