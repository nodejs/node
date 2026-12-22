// Flags: --experimental-stream-iter
'use strict';

// Tests for DuplexChannel abort(reason).

const common = require('../common');
const assert = require('assert');
const { duplex, ondrain, text } = require('stream/iter');

const dec = new TextDecoder();

// abort() returns a resolved promise and is idempotent.
(async () => {
  const [a] = duplex();
  assert.strictEqual(typeof a.abort, 'function');
  const p1 = a.abort(new Error('first'));
  assert.ok(p1 instanceof Promise);
  assert.strictEqual(await p1, undefined);
  assert.strictEqual(await a.abort(new Error('second')), undefined);
  // The first reason is kept.
  assert.strictEqual(a.writer.signal.reason.message, 'first');
})().then(common.mustCall());

// The writer is failed with the reason; data already written is delivered
// to the other end before it sees the reason.
(async () => {
  const [a, b] = duplex();
  const reason = new Error('aborted');
  a.writer.writeSync('hello');
  await a.abort(reason);
  assert.strictEqual(a.writer.canWrite, null);
  await assert.rejects(a.writer.write('more'), reason);
  assert.strictEqual(a.writer.signal.reason, reason);

  const iterator = b.readable[Symbol.asyncIterator]();
  const first = await iterator.next();
  assert.strictEqual(first.done, false);
  assert.strictEqual(dec.decode(first.value[0]), 'hello');
  await assert.rejects(iterator.next(), reason);
})().then(common.mustCall());

// The other end's pending and later writes, and its drain waiters, reject
// with the reason. abort() does not wait for the other end.
(async () => {
  const [a, b] = duplex({ budget: 1 });
  const reason = new Error('aborted');
  b.writer.writeSync('x');
  const pending = b.writer.write('y');
  const drain = ondrain(b.writer);
  await a.abort(reason);
  await assert.rejects(pending, reason);
  await assert.rejects(drain, reason);
  await assert.rejects(b.writer.write('z'), reason);
  assert.strictEqual(b.writer.writeSync('z'), false);
  assert.strictEqual(b.writer.signal.reason, reason);
  // Closing b reports the reason too: its writer is errored.
  await assert.rejects(b.close(), reason);
})().then(common.mustCall());

// This end's readable stops: a pending read finishes, it yields no data.
(async () => {
  const [a] = duplex();
  const iterator = a.readable[Symbol.asyncIterator]();
  const read = iterator.next();
  await a.abort(new Error('aborted'));
  assert.strictEqual((await read).done, true);
  assert.strictEqual((await iterator.next()).done, true);
})().then(common.mustCall());

(async () => {
  const [a, b] = duplex();
  b.writer.writeSync('discarded');
  await a.abort(new Error('aborted'));
  assert.strictEqual(await text(a.readable), '');
})().then(common.mustCall());

// No reason: an AbortError DOMException.
(async () => {
  const [a, b] = duplex();
  await a.abort();
  const reason = a.writer.signal.reason;
  assert.ok(reason instanceof DOMException);
  assert.strictEqual(reason.name, 'AbortError');
  assert.strictEqual(b.writer.signal.reason, reason);
  await assert.rejects(text(b.readable), reason);
})().then(common.mustCall());

// A pending close() rejects with the reason; close() after abort() returns
// the promise of the first close().
(async () => {
  const [a, b] = duplex();
  const reason = new Error('aborted while closing');
  a.writer.writeSync('unread');
  const closing = a.close();
  await a.abort(reason);
  await assert.rejects(closing, reason);
  assert.strictEqual(a.close(), closing);
  await assert.rejects(text(b.readable), reason);
})().then(common.mustCall());

(async () => {
  const [a] = duplex();
  await a.abort(new Error('aborted'));
  assert.strictEqual(await a.close(), undefined);
  assert.strictEqual(await a[Symbol.asyncDispose](), undefined);
})().then(common.mustCall());

// `await using` disposing an aborted channel does not throw.
(async () => {
  const [a, b] = duplex();
  {
    await using channel = a;
    channel.writer.writeSync('x');
    await channel.abort(new Error('aborted'));
  }
  await assert.rejects(text(b.readable), { message: 'aborted' });
})().then(common.mustCall());

// abort() after close() completed: the writer is already closed, so the
// other end still sees a normal end.
(async () => {
  const [a, b] = duplex();
  await a.close();
  await a.abort(new Error('late'));
  assert.strictEqual(await text(b.readable), '');
  assert.strictEqual(a.writer.signal.aborted, false);
})().then(common.mustCall());

// abort() after the duplex() signal aborted keeps the signal's reason.
(async () => {
  const ac = new AbortController();
  const [a, b] = duplex({ signal: ac.signal });
  const reason = new Error('signal');
  ac.abort(reason);
  await a.abort(new Error('late'));
  assert.strictEqual(a.writer.signal.reason, reason);
  assert.strictEqual(b.writer.signal.reason, reason);
})().then(common.mustCall());
