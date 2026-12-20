// Flags: --experimental-stream-iter
'use strict';

// throw(error) on the iterators of push(), pull(), Broadcast.push(),
// Share.pull(), merge() and from() is served in order: it waits until the
// next() calls made before it have settled, and those settle as they would
// have (with data, the end, or their own error). It then stops the iterator
// as return() would, and rejects with `error`. The calls made while it
// waits wait behind it: next() then reports the end, and throw() rejects
// with its own argument. A return() made while it waits settles the
// pending calls with the end at once, and the throw() rejects with
// `error`. With no call pending, throw() acts at once.

const common = require('../common');
const assert = require('assert');
const { setImmediate } = require('timers/promises');
const {
  broadcast, duplex, from, merge, ondrain, pull, push, share,
} = require('stream/iter');

const done = { done: true, value: undefined };
const bytesA = [new TextEncoder().encode('a')];

async function recordSettled(log, name, promise) {
  await Promise.allSettled([promise]);
  log.push(name);
}

// Records the order in which promises settle.
function recorder() {
  const log = [];
  return {
    log,
    track(name, promise) {
      recordSettled(log, name, promise);
      return promise;
    },
  };
}

// Each gives the iterator under test and the push() writer it reads from.
function fromPush(create) {
  return () => {
    const { writer, readable } = push();
    return { iterable: create(readable), writer };
  };
}

const statefulIdentity = {
  async *transform(source) {
    for await (const batch of source) {
      if (batch !== null) yield batch;
    }
  },
};

const factories = {
  'push': fromPush((readable) => readable),
  'push with transforms': () => {
    const { writer, readable } = push((c) => c);
    return { iterable: readable, writer };
  },
  'pull': fromPush((readable) => pull(readable, (c) => c)),
  'pull with a stateful transform': fromPush(
    (readable) => pull(readable, statefulIdentity)),
  'pull with a signal': fromPush(
    (readable) => pull(readable, { signal: new AbortController().signal })),
  'broadcast': () => {
    const { writer, broadcast: bc } = broadcast();
    return { iterable: bc.push(), writer };
  },
  'broadcast with transforms': () => {
    const { writer, broadcast: bc } = broadcast();
    return { iterable: bc.push((c) => c), writer };
  },
  'share': fromPush((readable) => share(readable).pull()),
  'share with transforms': fromPush(
    (readable) => share(readable).pull((c) => c)),
  'merge': fromPush((readable) => merge(readable)),
  'merge of two sources': fromPush(
    (readable) => merge(readable, from([]))),
  'from() of an async generator': fromPush((readable) => from(
    (async function*() { for await (const batch of readable) yield batch; })())),
  'from() of a toAsyncStreamable promise': fromPush((readable) => from({
    [Symbol.for('Stream.toAsyncStreamable')]() {
      return Promise.resolve(readable);
    },
  })),
};

// The pending next() gets the data written after throw() was called, then
// throw() rejects, and the calls made after it settle in order.
async function testPendingNextGetsData() {
  for (const [name, create] of Object.entries(factories)) {
    const { iterable, writer } = create();
    const it = iterable[Symbol.asyncIterator]();
    const { log, track } = recorder();
    const pending = track('next', it.next());
    await setImmediate();
    const error = new Error('thrown');
    const thrown = track('throw', it.throw(error));
    const after = track('next after', it.next());
    const error2 = new Error('thrown again');
    const thrown2 = track('throw after', it.throw(error2));
    await setImmediate();
    assert.deepStrictEqual(log, [], name);
    writer.writeSync('a');
    assert.deepStrictEqual({ ...await pending },
                           { done: false, value: bytesA }, name);
    await assert.rejects(thrown, (e) => e === error, name);
    assert.deepStrictEqual({ ...await after }, done, name);
    await assert.rejects(thrown2, (e) => e === error2, name);
    assert.deepStrictEqual(
      log, ['next', 'throw', 'next after', 'throw after'], name);
    assert.deepStrictEqual({ ...await it.next() }, done, name);
  }
}

// The pending next() settles with the end, or with its own error, not with
// the thrown error.
async function testPendingNextSettlesNormally() {
  for (const [name, create] of Object.entries(factories)) {
    for (const how of ['end', 'fail']) {
      const { iterable, writer } = create();
      const it = iterable[Symbol.asyncIterator]();
      const pending = it.next();
      await setImmediate();
      const error = new Error('thrown');
      const thrown = it.throw(error);
      const failure = new Error('failed');
      if (how === 'end') {
        writer.endSync();
        assert.deepStrictEqual({ ...await pending }, done, name);
      } else {
        writer.fail(failure);
        await assert.rejects(pending, (e) => e === failure, name);
      }
      await assert.rejects(thrown, (e) => e === error, name);
      assert.deepStrictEqual({ ...await it.next() }, done, name);
    }
  }
}

// return() while a throw() waits: the pending next() reports the end at
// once, and the throw() rejects with its argument.
async function testReturnWhileThrowWaits() {
  for (const [name, create] of Object.entries(factories)) {
    const { iterable } = create();
    const it = iterable[Symbol.asyncIterator]();
    const { log, track } = recorder();
    const pending = track('next', it.next());
    await setImmediate();
    const error = new Error('thrown');
    const thrown = track('throw', it.throw(error));
    const after = track('next after', it.next());
    await setImmediate();
    const returned = it.return();
    assert.deepStrictEqual({ ...await pending }, done, name);
    await assert.rejects(thrown, (e) => e === error, name);
    assert.deepStrictEqual({ ...await after }, done, name);
    assert.strictEqual((await returned).done, true, name);
    assert.deepStrictEqual(log, ['next', 'throw', 'next after'], name);
    assert.deepStrictEqual({ ...await it.next() }, done, name);
  }
}

// With no call pending, throw() rejects at once, without waiting for data.
async function testNoPendingCall() {
  for (const [name, create] of Object.entries(factories)) {
    for (const started of [false, true]) {
      const { iterable, writer } = create();
      const it = iterable[Symbol.asyncIterator]();
      if (started) {
        writer.writeSync('a');
        assert.deepStrictEqual({ ...await it.next() },
                               { done: false, value: bytesA }, name);
      }
      const error = new Error('thrown');
      await assert.rejects(it.throw(error), (e) => e === error, name);
      assert.deepStrictEqual({ ...await it.next() }, done, name);
    }
  }
}

// from() of a sync iterable whose value is a promise: throw() waits for it.
async function testFromNestedPromise() {
  const { promise, resolve } = Promise.withResolvers();
  const it = from([promise])[Symbol.asyncIterator]();
  const pending = it.next();
  await setImmediate();
  const error = new Error('thrown');
  const thrown = it.throw(error);
  let settled = false;
  thrown.catch(() => { settled = true; });
  await setImmediate();
  assert.strictEqual(settled, false);
  resolve('a');
  assert.deepStrictEqual({ ...await pending }, { done: false, value: bytesA });
  await assert.rejects(thrown, (e) => e === error);
  assert.deepStrictEqual({ ...await it.next() }, done);
}

// The upstream is closed once throw() runs, not before.
async function testUpstreamClosedOnceThrowRuns() {
  const log = [];
  let release;
  const source = {
    [Symbol.asyncIterator]() {
      return {
        next() {
          log.push('next');
          return new Promise((resolve) => {
            release = () => resolve({ done: false, value: bytesA });
          });
        },
        return() {
          log.push('return');
          return Promise.resolve(done);
        },
      };
    },
  };
  for (const create of [
    () => from(source),
    () => pull(source, (c) => c),
    () => merge(source),
  ]) {
    log.length = 0;
    const it = create()[Symbol.asyncIterator]();
    const pending = it.next();
    await setImmediate();
    const error = new Error('thrown');
    const thrown = it.throw(error);
    await setImmediate();
    assert.deepStrictEqual(log, ['next']);
    release();
    assert.deepStrictEqual({ ...await pending },
                           { done: false, value: bytesA });
    await assert.rejects(thrown, (e) => e === error);
    assert.deepStrictEqual(log, ['next', 'return']);
  }
}

// The transforms' signal aborts once throw() runs, as for return().
async function testTransformSignal() {
  const { writer, readable } = push();
  let signal;
  const it = pull(readable, (batch, options) => {
    signal = options.signal;
    return batch;
  })[Symbol.asyncIterator]();
  writer.writeSync('a');
  await it.next();
  const pending = it.next();
  await setImmediate();
  const error = new Error('thrown');
  const thrown = it.throw(error);
  await setImmediate();
  assert.strictEqual(signal.aborted, false);
  writer.writeSync('a');
  await pending;
  await assert.rejects(thrown, (e) => e === error);
  assert.strictEqual(signal.aborted, true);
  assert.strictEqual(signal.reason.name, 'AbortError');
}

// A broadcast or share consumer is detached once throw() runs.
async function testConsumerDetached() {
  const { writer, broadcast: bc } = broadcast();
  const it = bc.push()[Symbol.asyncIterator]();
  const pending = it.next();
  await setImmediate();
  const thrown = it.throw(new Error('thrown'));
  await setImmediate();
  assert.strictEqual(bc.consumerCount, 1);
  writer.writeSync('a');
  await pending;
  await assert.rejects(thrown, { message: 'thrown' });
  assert.strictEqual(bc.consumerCount, 0);

  const sh = share(from('a'));
  const consumer = sh.pull()[Symbol.asyncIterator]();
  await consumer.next();
  assert.strictEqual(sh.consumerCount, 1);
  await assert.rejects(consumer.throw(new Error('thrown')),
                       { message: 'thrown' });
  assert.strictEqual(sh.consumerCount, 0);
}

// A push() writer whose consumer threw is stopped as when the consumer
// returns: writes reject and writer.signal aborts with the same error as
// after return(), drain waiters resolve with false, and the other end of a
// duplex channel closes cleanly.
async function testPushWriter() {
  for (const withTransforms of [false, true]) {
    const { writer, readable } = withTransforms ?
      push((c) => c, { budget: 1 }) : push({ budget: 1 });
    writer.writeSync('ab');
    const drain = ondrain(writer);
    const it = readable[Symbol.asyncIterator]();
    const error = new Error('thrown');
    await assert.rejects(it.throw(error), (e) => e === error);
    assert.strictEqual(await drain, false);
    assert.strictEqual(writer.canWrite, null);
    await assert.rejects(writer.write('a'),
                         { code: 'ERR_INVALID_STATE', name: 'TypeError' });
    assert.strictEqual(writer.signal.aborted, true);
    assert.strictEqual(writer.signal.reason.code, 'ERR_INVALID_STATE');
  }

  const [a, b] = duplex();
  await assert.rejects(b.readable[Symbol.asyncIterator]().throw(
    new Error('thrown')), { message: 'thrown' });
  await a.close();
}

// After a failure, return() makes later reads of a broadcast or share
// consumer report the end, as throw() does.
async function testReturnAfterFailureReportsEnd() {
  const error = new Error('boom');
  {
    const { writer, broadcast: bc } = broadcast();
    const it = bc.push()[Symbol.asyncIterator]();
    writer.fail(error);
    await assert.rejects(it.next(), error);
    await assert.rejects(it.next(), error);
    assert.deepStrictEqual({ ...await it.return() }, done);
    assert.deepStrictEqual({ ...await it.next() }, done);
  }
  {
    async function* source() {
      yield bytesA;
      throw error;
    }
    const it = share(source()).pull()[Symbol.asyncIterator]();
    await it.next();
    await assert.rejects(it.next(), error);
    await assert.rejects(it.next(), error);
    assert.deepStrictEqual({ ...await it.return() }, done);
    assert.deepStrictEqual({ ...await it.next() }, done);
  }
}

(async () => {
  await testPendingNextGetsData();
  await testPendingNextSettlesNormally();
  await testReturnWhileThrowWaits();
  await testNoPendingCall();
  await testFromNestedPromise();
  await testUpstreamClosedOnceThrowRuns();
  await testTransformSignal();
  await testConsumerDetached();
  await testPushWriter();
  await testReturnAfterFailureReportsEnd();
})().then(common.mustCall());
