// Flags: --experimental-stream-iter
'use strict';

// Tests for the lazy writer.signal of push(), broadcast() and duplex()
// writers: it aborts when the writer stops for a reason other than end().

const common = require('../common');
const assert = require('assert');
const { broadcast, duplex, push } = require('stream/iter');

function assertAbortError(reason) {
  assert.ok(reason instanceof DOMException);
  assert.strictEqual(reason.name, 'AbortError');
}

// Every get returns the same AbortSignal, not aborted while the writer is open.
{
  const { writer } = push();
  const signal = writer.signal;
  assert.ok(signal instanceof AbortSignal);
  assert.strictEqual(writer.signal, signal);
  assert.strictEqual(signal.aborted, false);
}

// fail(reason) aborts the signal with that reason.
{
  const { writer } = push();
  const signal = writer.signal;
  const reason = new Error('boom');
  signal.addEventListener('abort', common.mustCall(() => {
    // Aborted last: the writer is already errored.
    assert.strictEqual(writer.canWrite, null);
  }));
  writer.fail(reason);
  assert.strictEqual(signal.aborted, true);
  assert.strictEqual(signal.reason, reason);
  // A later fail() does not change the reason.
  writer.fail(new Error('other'));
  assert.strictEqual(signal.reason, reason);
}

// fail() with no argument: the default AbortError.
{
  const { writer } = push();
  const signal = writer.signal;
  writer.fail();
  assert.strictEqual(signal.aborted, true);
  assertAbortError(signal.reason);
}

// First read after the writer stopped: created already aborted.
{
  const { writer } = push();
  const reason = new Error('boom');
  writer.fail(reason);
  const signal = writer.signal;
  assert.strictEqual(signal.aborted, true);
  assert.strictEqual(signal.reason, reason);
  assert.strictEqual(writer.signal, signal);
}

// The push() signal option aborts the writer's signal through fail().
{
  const ac = new AbortController();
  const { writer } = push({ signal: ac.signal });
  const signal = writer.signal;
  assert.notStrictEqual(signal, ac.signal);
  const reason = new Error('option abort');
  ac.abort(reason);
  assert.strictEqual(signal.aborted, true);
  assert.strictEqual(signal.reason, reason);
}

// A writer that ends normally never aborts its signal, even after the
// consumer stops reading.
(async () => {
  const { writer, readable } = push();
  const signal = writer.signal;
  signal.addEventListener('abort', common.mustNotCall());
  writer.writeSync('a');
  const ending = writer.end();
  // eslint-disable-next-line no-unused-vars
  for await (const _ of readable);
  assert.strictEqual(await ending, 1);
  writer.fail(new Error('ignored'));
  assert.strictEqual(signal.aborted, false);
  assert.strictEqual(writer.signal.aborted, false);
})().then(common.mustCall());

// endSync() closes without aborting.
{
  const { writer } = push();
  assert.strictEqual(writer.endSync(), 0);
  assert.strictEqual(writer.signal.aborted, false);
}

// Consumer return() aborts the signal with the error later writes reject
// with, after pending writes and drain waiters are settled.
(async () => {
  const { writer, readable } = push({ budget: 1 });
  const signal = writer.signal;
  writer.writeSync('a');
  const pending = writer.write('b');
  const iterator = readable[Symbol.asyncIterator]();
  let pendingSettled = false;
  pending.catch(common.mustCall(() => { pendingSettled = true; }));
  signal.addEventListener('abort', common.mustCall(() => {
    assert.strictEqual(writer.canWrite, null);
  }));
  await iterator.return();
  assert.strictEqual(signal.aborted, true);
  assert.ok(signal.reason instanceof TypeError);
  assert.strictEqual(signal.reason.code, 'ERR_INVALID_STATE');
  await assert.rejects(pending, signal.reason);
  assert.ok(pendingSettled);
  await assert.rejects(writer.write('c'), signal.reason);
})().then(common.mustCall());

// A consumer break aborts the signal of a writer that is closing with data
// left to deliver.
(async () => {
  const { writer, readable } = push({ budget: 1 });
  const signal = writer.signal;
  writer.writeSync('a');
  // Waits for buffer space: it is not read before the break.
  const writing = writer.write('b');
  const ending = writer.end();
  // eslint-disable-next-line no-unused-vars
  for await (const _ of readable) break;
  await writing;
  await assert.rejects(ending, signal.reason);
  assert.strictEqual(signal.aborted, true);
})().then(common.mustCall());

// Consumer throw() stops the consumer as return() does: the signal aborts
// with the same reason as for return(), not with the thrown error.
(async () => {
  const { writer, readable } = push();
  const signal = writer.signal;
  const error = new Error('consumer threw');
  const iterator = readable[Symbol.asyncIterator]();
  await assert.rejects(iterator.throw(error), error);
  assert.strictEqual(signal.aborted, true);
  assert.notStrictEqual(signal.reason, error);
  assert.strictEqual(signal.reason.code, 'ERR_INVALID_STATE');
  assert.strictEqual(signal.reason.name, 'TypeError');
})().then(common.mustCall());

// The consumer stopping after the writer already failed keeps the reason.
(async () => {
  const { writer, readable } = push();
  const reason = new Error('failed first');
  writer.writeSync('a');
  writer.fail(reason);
  const iterator = readable[Symbol.asyncIterator]();
  await iterator.next();
  await iterator.return();
  assert.strictEqual(writer.signal.reason, reason);
})().then(common.mustCall());

// Broadcast writer: fail(), cancel() with and without a reason.
{
  const { writer } = broadcast();
  const signal = writer.signal;
  assert.strictEqual(writer.signal, signal);
  const reason = new Error('boom');
  writer.fail(reason);
  assert.strictEqual(signal.aborted, true);
  assert.strictEqual(signal.reason, reason);
}

{
  const { writer, broadcast: bc } = broadcast();
  const signal = writer.signal;
  const reason = new Error('cancelled');
  signal.addEventListener('abort', common.mustCall(() => {
    assert.strictEqual(writer.canWrite, null);
  }));
  bc.cancel(reason);
  assert.strictEqual(signal.aborted, true);
  assert.strictEqual(signal.reason, reason);
}

{
  const { writer, broadcast: bc } = broadcast();
  const signal = writer.signal;
  bc.cancel();
  assert.strictEqual(signal.aborted, true);
  assert.ok(signal.reason instanceof TypeError);
  assert.strictEqual(signal.reason.code, 'ERR_INVALID_STATE');
}

// Broadcast cancel() first read after the cancel: created already aborted.
{
  const { writer, broadcast: bc } = broadcast();
  const reason = new Error('cancelled');
  bc.cancel(reason);
  assert.strictEqual(writer.signal.aborted, true);
  assert.strictEqual(writer.signal.reason, reason);
}

// Broadcast cancel() after the writer closed or failed does not change it.
(async () => {
  const { writer, broadcast: bc } = broadcast();
  assert.strictEqual(await writer.end(), 0);
  bc.cancel(new Error('late'));
  assert.strictEqual(writer.signal.aborted, false);

  const { writer: w2, broadcast: bc2 } = broadcast();
  const reason = new Error('first');
  w2.fail(reason);
  bc2.cancel(new Error('late'));
  assert.strictEqual(w2.signal.reason, reason);
})().then(common.mustCall());

// The broadcast() signal option aborts the writer's signal.
{
  const ac = new AbortController();
  const { writer } = broadcast({ signal: ac.signal });
  const signal = writer.signal;
  const reason = new Error('option abort');
  ac.abort(reason);
  assert.strictEqual(signal.aborted, true);
  assert.strictEqual(signal.reason, reason);
}

// Duplex writers: the peer stopping to read, the duplex() signal option.
(async () => {
  const [a, b] = duplex();
  const signal = a.writer.signal;
  // The peer closing stops reading from a: a's writer is cancelled.
  await b.close();
  assert.strictEqual(signal.aborted, true);
  assert.ok(signal.reason instanceof TypeError);
  // The writer of b was ended by close(): its signal does not abort.
  assert.strictEqual(b.writer.signal.aborted, false);
  await a.close();
})().then(common.mustCall());

{
  const ac = new AbortController();
  const [a, b] = duplex({ signal: ac.signal });
  const reason = new Error('duplex abort');
  const signalA = a.writer.signal;
  ac.abort(reason);
  assert.strictEqual(signalA.reason, reason);
  assert.strictEqual(b.writer.signal.reason, reason);
}
