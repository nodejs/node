// Flags: --experimental-stream-iter
'use strict';

// pipeToSync() throws a stopped writer's reason, as exposed by
// writer.signal, when a write is refused or endSync() returns -1.

const common = require('../common');
const assert = require('assert');
const { pipeToSync, push } = require('stream/iter');

const enc = new TextEncoder();

// A sync writer whose signal is a getter that counts the gets.
function createWriter({ accept = true, endResult = 0, signal } = {}) {
  const writer = {
    signalGets: 0,
    failed: [],
    writeSync() { return accept; },
    writevSync() { return accept; },
    endSync() { return endResult; },
    fail(reason) { this.failed.push(reason); },
    get signal() {
      this.signalGets++;
      return signal;
    },
  };
  return writer;
}

function abortedSignal(reason) {
  return AbortSignal.abort(reason);
}

// A failed push writer: writeSync() returns false, the fail reason is thrown.
{
  const { writer } = push();
  const reason = new Error('writer failed');
  writer.fail(reason);
  assert.throws(() => pipeToSync(['a'], writer), reason);
}

// fail() with no argument: the signal's default AbortError is thrown.
{
  const { writer } = push();
  writer.fail();
  assert.throws(() => pipeToSync(['a'], writer), { name: 'AbortError' });
}

// The consumer stopped reading: its TypeError is thrown, not a RangeError.
(async () => {
  const { writer, readable } = push();
  await readable[Symbol.asyncIterator]().return();
  assert.throws(() => pipeToSync(['a'], writer), {
    name: 'TypeError',
    code: 'ERR_INVALID_STATE',
  });
})().then(common.mustCall());

// A writer stopping during the pipe: multi-chunk batches with writevSync().
{
  const { writer } = push();
  const reason = new Error('stopped mid-pipe');
  function* source() {
    yield [enc.encode('a'), enc.encode('b')];
    writer.fail(reason);
    yield [enc.encode('c'), enc.encode('d')];
  }
  assert.throws(() => pipeToSync(source(), writer), reason);
}

// Multi-chunk batches without writevSync().
{
  const reason = new Error('no writev');
  const writer = createWriter({ accept: false, signal: abortedSignal(reason) });
  delete writer.writevSync;
  assert.throws(
    () => pipeToSync([[enc.encode('a'), enc.encode('b')]], writer), reason);
  assert.strictEqual(writer.signalGets, 1);
  // The error steps still apply: the writer is failed with the reason.
  assert.deepStrictEqual(writer.failed, [reason]);
}

// preventFail: the reason is thrown without failing the writer.
{
  const reason = new Error('prevent fail');
  const writer = createWriter({ accept: false, signal: abortedSignal(reason) });
  assert.throws(
    () => pipeToSync(['a'], writer, { preventFail: true }), reason);
  assert.deepStrictEqual(writer.failed, []);
}

// A budget that is exhausted, not a stopped writer: the RangeError.
{
  const { writer } = push({ budget: 1 });
  writer.writeSync('x');
  assert.throws(() => pipeToSync(['a'], writer, { preventFail: true }), {
    name: 'RangeError',
    code: 'ERR_OUT_OF_RANGE',
  });
  assert.strictEqual(writer.signal.aborted, false);
}

// A signal that is not aborted, absent, or not an AbortSignal: RangeError.
for (const signal of [
  new AbortController().signal,
  undefined,
  { aborted: true, reason: new Error('not a signal') },
]) {
  const writer = createWriter({ accept: false, signal });
  assert.throws(() => pipeToSync(['a'], writer), {
    name: 'RangeError',
    code: 'ERR_OUT_OF_RANGE',
  });
  assert.strictEqual(writer.signalGets, 1);
}

// The signal is not read when the pipe succeeds.
{
  const writer = createWriter({ signal: abortedSignal() });
  assert.strictEqual(pipeToSync(['ab', [enc.encode('c'), enc.encode('d')]],
                                writer), 4);
  assert.strictEqual(writer.signalGets, 0);
}

// An exception from the signal getter is thrown, and fails the writer.
{
  const error = new Error('getter threw');
  const writer = createWriter({ accept: false });
  Object.defineProperty(writer, 'signal', {
    get() { throw error; },
  });
  assert.throws(() => pipeToSync(['a'], writer), error);
  assert.deepStrictEqual(writer.failed, [error]);
}

// endSync() returning -1 with an aborted signal: the reason, not a TypeError.
{
  const reason = new Error('could not close');
  const writer = createWriter({ endResult: -1, signal: abortedSignal(reason) });
  assert.throws(() => pipeToSync(['a'], writer), reason);
  assert.strictEqual(writer.signalGets, 1);
  assert.deepStrictEqual(writer.failed, [reason]);
}

// endSync() returning -1 without a stopped writer: still the TypeError, and
// the writer is not failed by default.
{
  const writer = createWriter({
    endResult: -1,
    signal: new AbortController().signal,
  });
  assert.throws(() => pipeToSync(['a'], writer), {
    name: 'TypeError',
    code: 'ERR_INVALID_STATE',
  });
  assert.strictEqual(writer.signalGets, 1);
  assert.deepStrictEqual(writer.failed, []);
}

// A push writer failed before endSync(): the fail reason.
{
  const { writer } = push();
  const reason = new Error('failed before end');
  function* source() {
    yield [enc.encode('a')];
    writer.fail(reason);
  }
  assert.throws(() => pipeToSync(source(), writer), reason);
}
