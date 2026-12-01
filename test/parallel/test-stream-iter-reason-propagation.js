// Flags: --experimental-stream-iter
'use strict';

const common = require('../common');
const assert = require('assert');
const {
  Broadcast,
  broadcast,
  from,
  fromSync,
  pipeTo,
  pipeToSync,
  pull,
  push,
  share,
  shareSync,
} = require('stream/iter');

const reasons = [undefined, null, false, 0, '', 'failure'];

async function rejectsWith(promise, expected) {
  await assert.rejects(promise, (reason) => reason === expected);
}

function throwsWith(fn, expected) {
  assert.throws(fn, (reason) => reason === expected);
}

function asyncThrowingSource(reason) {
  return {
    __proto__: null,
    [Symbol.asyncIterator]() {
      return {
        __proto__: null,
        next() { return Promise.reject(reason); },
      };
    },
  };
}

function syncThrowingSource(reason) {
  return {
    __proto__: null,
    [Symbol.iterator]() {
      return {
        __proto__: null,
        next() { throw reason; },
      };
    },
  };
}

async function testPipeReasons() {
  for (const reason of reasons) {
    let asyncFailCalled = false;
    let asyncFailReason;
    const asyncWriter = {
      __proto__: null,
      write() {},
      fail(error) { asyncFailCalled = true; asyncFailReason = error; },
    };
    const asyncSource = asyncThrowingSource(reason);

    await rejectsWith(pipeTo(asyncSource, asyncWriter), reason);
    assert.strictEqual(asyncFailCalled, true);
    assert.strictEqual(asyncFailReason, reason);

    let syncFailCalled = false;
    let syncFailReason;
    const syncWriter = {
      __proto__: null,
      writeSync() { return true; },
      endSync() { return 0; },
      fail(error) { syncFailCalled = true; syncFailReason = error; },
    };
    const syncSource = syncThrowingSource(reason);

    throwsWith(() => pipeToSync(syncSource, syncWriter), reason);
    assert.strictEqual(syncFailCalled, true);
    assert.strictEqual(syncFailReason, reason);
  }
}

async function testSharedSourceReasons() {
  for (const reason of reasons) {
    const asyncSource = asyncThrowingSource(reason);
    const asyncIterator = share(asyncSource).pull()[Symbol.asyncIterator]();
    await rejectsWith(asyncIterator.next(), reason);

    const syncSource = syncThrowingSource(reason);
    const syncIterator = shareSync(syncSource).pull()[Symbol.iterator]();
    throwsWith(() => syncIterator.next(), reason);
  }
}

async function testBroadcastFromReason() {
  const reason = 'source failure';
  const source = asyncThrowingSource(reason);
  const { broadcast: channel } = Broadcast.from(source);
  await rejectsWith(channel.push()[Symbol.asyncIterator]().next(), reason);
}

// fail() with an undefined reason fails the writer with an AbortError: the
// writer's signal gives that error.
function failReason(writer, reason) {
  if (reason !== undefined) return reason;
  const error = writer.signal.reason;
  assert.strictEqual(error.name, 'AbortError');
  return error;
}

async function testWriterFailReasons() {
  for (const reason of reasons) {
    const pushed = push();
    pushed.writer.fail(reason);
    const pushedReason = failReason(pushed.writer, reason);
    await rejectsWith(
      pushed.readable[Symbol.asyncIterator]().next(), pushedReason);
    await rejectsWith(pushed.writer.write('data'), pushedReason);
    await rejectsWith(pushed.writer.end(), pushedReason);

    const broadcasted = broadcast();
    const iterator = broadcasted.broadcast.push()[Symbol.asyncIterator]();
    const pendingRead = iterator.next();
    broadcasted.writer.fail(reason);
    const broadcastedReason = failReason(broadcasted.writer, reason);
    await rejectsWith(pendingRead, broadcastedReason);
    await rejectsWith(broadcasted.writer.write('data'), broadcastedReason);
    await rejectsWith(broadcasted.writer.end(), broadcastedReason);
    await rejectsWith(
      broadcasted.broadcast.push()[Symbol.asyncIterator]().next(),
      broadcastedReason);
  }
}

async function testDisposeFailsWithAbortError() {
  const pushed = push();
  pushed.writer[Symbol.dispose]();
  const pushedReason = failReason(pushed.writer, undefined);
  await rejectsWith(
    pushed.readable[Symbol.asyncIterator]().next(), pushedReason);

  const broadcasted = broadcast();
  const next = broadcasted.broadcast
    .push()[Symbol.asyncIterator]().next();
  broadcasted.writer[Symbol.dispose]();
  await rejectsWith(next, failReason(broadcasted.writer, undefined));
}

async function testExplicitUndefinedCancellation() {
  const broadcasted = broadcast();
  const broadcastNext = broadcasted.broadcast
    .push()[Symbol.asyncIterator]().next();
  // An undefined reason is treated as no reason: consumers finish.
  broadcasted.broadcast.cancel(undefined);
  assert.deepStrictEqual({ ...await broadcastNext },
                         { done: true, value: undefined });

  const shared = share(from('data'));
  const shareIterator = shared.pull()[Symbol.asyncIterator]();
  shared.cancel(undefined);
  assert.deepStrictEqual({ ...await shareIterator.next() },
                         { done: true, value: undefined });

  const syncShared = shareSync(fromSync('data'));
  const syncIterator = syncShared.pull()[Symbol.iterator]();
  syncShared.cancel(undefined);
  assert.deepStrictEqual({ ...syncIterator.next() },
                         { done: true, value: undefined });
}

async function testPendingWriteAbortReasons() {
  const chunk = new Uint8Array(16384);

  const pushed = push({ budget: chunk.byteLength });
  pushed.writer.writeSync(chunk);
  const pushController = new AbortController();
  const pushWrite = pushed.writer.write('data', {
    signal: pushController.signal,
  });
  pushController.abort(null);
  await rejectsWith(pushWrite, null);

  const broadcasted = broadcast({ budget: chunk.byteLength });
  broadcasted.broadcast.push();
  broadcasted.writer.writeSync(chunk);
  const broadcastController = new AbortController();
  const broadcastWrite = broadcasted.writer.write('data', {
    signal: broadcastController.signal,
  });
  broadcastController.abort(null);
  await rejectsWith(broadcastWrite, null);
  broadcasted.broadcast.cancel();
}

async function testTransformReasons() {
  for (const thrownReason of [undefined, 'transform failure']) {
    let observedReason;
    const watchSignal = (batch, { signal }) => {
      signal.addEventListener('abort', () => {
        observedReason = signal.reason;
      }, { once: true });
      return batch;
    };
    const throwReason = () => { throw thrownReason; };
    const transformed = pull(from('data'), watchSignal, throwReason);
    const iterator = transformed[Symbol.asyncIterator]();
    await rejectsWith(iterator.next(), thrownReason);
    assert.strictEqual(observedReason, thrownReason);
  }

  const controller = new AbortController();
  const started = Promise.withResolvers();
  const waitForAbort = (batch, { signal }) => {
    started.resolve();
    const { promise, reject } = Promise.withResolvers();
    signal.addEventListener('abort', () => reject(signal.reason), {
      once: true,
    });
    return promise;
  };
  const abortedIterator = pull(from('data'), waitForAbort, {
    signal: controller.signal,
  })[Symbol.asyncIterator]();
  const next = abortedIterator.next();
  await started.promise;
  controller.abort(null);
  await rejectsWith(next, null);
}

// throw() rejects with its argument, even undefined. It stops the pipeline
// as return() does, so the transforms' signal aborts with an AbortError.
async function testIteratorThrowReason() {
  const reason = undefined;
  let observedReason;
  const transformed = pull(from('data'), (batch, { signal }) => {
    signal.addEventListener('abort', () => {
      observedReason = signal.reason;
    }, { once: true });
    return batch;
  });
  const iterator = transformed[Symbol.asyncIterator]();

  await iterator.next();
  await rejectsWith(iterator.throw(reason), reason);
  assert.strictEqual(observedReason.name, 'AbortError');
}

async function testErroredWriterPrecedesOperationSignal() {
  const failure = 0;
  const consumerReason = 'consumer failure';
  const signal = AbortSignal.abort(null);
  const { writer, readable } = push();
  const iterator = readable[Symbol.asyncIterator]();

  writer.fail(failure);

  await rejectsWith(writer.write('data', { signal }), failure);
  await rejectsWith(writer.end({ signal }), failure);
  await rejectsWith(iterator.throw(consumerReason), consumerReason);
  await rejectsWith(writer.write('data'), failure);
}

async function testCompletedBroadcastConsumerStaysCompleted() {
  const { writer, broadcast: channel } = broadcast();
  const iterator = channel.push()[Symbol.asyncIterator]();

  await iterator.return();
  writer.fail(undefined);

  assert.deepStrictEqual({ ...await iterator.next() }, {
    done: true,
    value: undefined,
  });
}

Promise.all([
  testPipeReasons(),
  testSharedSourceReasons(),
  testBroadcastFromReason(),
  testWriterFailReasons(),
  testDisposeFailsWithAbortError(),
  testExplicitUndefinedCancellation(),
  testPendingWriteAbortReasons(),
  testTransformReasons(),
  testIteratorThrowReason(),
  testErroredWriterPrecedesOperationSignal(),
  testCompletedBroadcastConsumerStaysCompleted(),
]).then(common.mustCall());
