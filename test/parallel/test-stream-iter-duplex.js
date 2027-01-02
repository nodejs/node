// Flags: --experimental-stream-iter
'use strict';

const common = require('../common');
const assert = require('assert');
const { bytes, dump, duplex, push, text } = require('stream/iter');
const { setImmediate } = require('timers/promises');

// =============================================================================
// Basic duplex
// =============================================================================

async function testBasicDuplex() {
  const [channelA, channelB] = duplex();

  // A writes, B reads
  await channelA.writer.write('hello from A');
  const closing = channelA.close();
  const dataAtB = await text(channelB.readable);
  await closing;
  assert.strictEqual(dataAtB, 'hello from A');
}

async function testBidirectional() {
  const [channelA, channelB] = duplex();

  await channelA.writer.write('A to B');
  await channelB.writer.write('B to A');

  const endA = channelA.writer.end();
  const endB = channelB.writer.end();
  const [dataAtA, dataAtB] = await Promise.all([
    text(channelA.readable),
    text(channelB.readable),
  ]);
  await Promise.all([endA, endB]);
  await Promise.all([channelA.close(), channelB.close()]);

  assert.strictEqual(dataAtB, 'A to B');
  assert.strictEqual(dataAtA, 'B to A');
}

async function testMultipleWrites() {
  const [channelA, channelB] = duplex({ budget: 16384 });

  await channelA.writer.write('one');
  await channelA.writer.write('two');
  await channelA.writer.write('three');
  const closing = channelA.close();
  const data = await text(channelB.readable);
  await closing;
  assert.strictEqual(data, 'onetwothree');
}

async function testChannelClose() {
  const [channelA, channelB] = duplex();
  const iteratorA = channelA.readable[Symbol.asyncIterator]();
  const otherIteratorA = channelA.readable[Symbol.asyncIterator]();
  const pendingRead = iteratorA.next();

  const closing = channelA.close();
  assert.strictEqual(channelA.close(), closing);
  await closing;

  assert.strictEqual((await pendingRead).done, true);
  assert.strictEqual((await otherIteratorA.next()).done, true);
  assert.strictEqual(
    (await channelA.readable[Symbol.asyncIterator]().next()).done, true);
  await assert.rejects(channelB.writer.write('late'), {
    code: 'ERR_INVALID_STATE',
  });

  // B's readable should end (A -> B direction is closed)
  const batches = [];
  for await (const batch of channelB.readable) {
    batches.push(batch);
  }
  assert.strictEqual(batches.length, 0);
}

async function testConcurrentChannelClose() {
  const [channelA, channelB] = duplex();

  const results = await Promise.allSettled([
    channelA.close(),
    channelB.close(),
  ]);

  assert.deepStrictEqual(results, [
    { status: 'fulfilled', value: undefined },
    { status: 'fulfilled', value: undefined },
  ]);
}

async function testWithOptions() {
  const [channelA, channelB] = duplex({
    budget: 16384,
    backpressure: 'strict',
  });

  await channelA.writer.write('msg');
  const closing = channelA.close();
  const data = await text(channelB.readable);
  await closing;
  assert.strictEqual(data, 'msg');
}

async function testPerChannelOptions() {
  const [channelA, channelB] = duplex({
    a: { budget: 16384 },
    b: { budget: 16384 },
  });

  // Channel A -> B direction uses A's options
  // Channel B -> A direction uses B's options
  await channelA.writer.write('from-a');
  await channelB.writer.write('from-b');

  const endA = channelA.writer.end();
  const endB = channelB.writer.end();

  const [dataAtA, dataAtB] = await Promise.all([
    text(channelA.readable),
    text(channelB.readable),
  ]);
  await Promise.all([endA, endB]);
  await Promise.all([channelA.close(), channelB.close()]);

  assert.strictEqual(dataAtB, 'from-a');
  assert.strictEqual(dataAtA, 'from-b');
}

async function testPerChannelOptionsMapping() {
  const strict = { budget: 1, backpressure: 'strict' };
  const dropNewest = { budget: 2, backpressure: 'drop-newest' };
  for (const options of [
    { a: strict, b: dropNewest },
    { ...dropNewest, a: strict },
    { ...strict, b: dropNewest },
  ]) {
    const [a, b] = duplex(options);

    assert.strictEqual(a.writer.writeSync('1'), true);
    assert.strictEqual(a.writer.canWrite, false);
    assert.strictEqual(a.writer.writeSync('2'), false);

    assert.strictEqual(b.writer.writeSync('1'), true);
    assert.strictEqual(b.writer.canWrite, true);
    assert.strictEqual(b.writer.writeSync('2'), true);
    assert.strictEqual(b.writer.canWrite, false);
    assert.strictEqual(b.writer.writeSync('3'), true);

    const ends = [a.writer.end(), b.writer.end()];
    assert.strictEqual(await text(b.readable), '1');
    assert.strictEqual(await text(a.readable), '12');
    await Promise.all(ends);
    await Promise.all([a.close(), b.close()]);
  }
}

async function testAbortSignal() {
  const ac = new AbortController();
  const [channelA] = duplex({ signal: ac.signal });

  ac.abort();

  // Both directions should error
  await assert.rejects(
    async () => {
      for await (const _ of channelA.readable) {
        assert.fail('Should not reach here');
      }
    },
    (err) => err.name === 'AbortError',
  );
}

async function testWriterEndWithPreAbortedSignal() {
  const [channelA, channelB] = duplex();
  const reason = new Error('end aborted');

  await assert.rejects(
    channelA.writer.end({ signal: AbortSignal.abort(reason) }),
    (error) => error === reason,
  );

  await channelA.writer.write('still open');
  const completedEnd = channelA.writer.end();
  assert.strictEqual(await text(channelB.readable), 'still open');
  assert.strictEqual(await completedEnd, 10);
  await channelB.close();
}

async function testEmptyDuplex() {
  const [channelA, channelB] = duplex();

  await channelA.writer.end();
  await channelB.writer.end();

  const dataAtA = await bytes(channelA.readable);
  const dataAtB = await bytes(channelB.readable);
  await Promise.all([channelA.close(), channelB.close()]);

  assert.strictEqual(dataAtA.byteLength, 0);
  assert.strictEqual(dataAtB.byteLength, 0);
}

async function testCloseWaitsForDrain() {
  const [channelA, channelB] = duplex();
  await channelA.writer.write('buffered');

  let closed = false;
  const closing = channelA.close().then(common.mustCall(() => {
    closed = true;
  }));
  await setImmediate();
  assert.strictEqual(closed, false);

  assert.strictEqual(await text(channelB.readable), 'buffered');
  await closing;
}

async function testClosePropagatesWriterFailure() {
  const [channelA] = duplex();
  const reason = new Error('writer failed');
  channelA.writer.fail(reason);
  await assert.rejects(channelA.close(), (error) => error === reason);
}

// Channel fail propagation
async function testChannelFail() {
  const [a, b] = duplex();
  a.writer.fail(new Error('channel failed'));
  await assert.rejects(async () => {
    await dump(b.readable);
  }, { message: 'channel failed' });
  await b.close();
}

// Abort signal affects both channels
async function testAbortSignalBothChannels() {
  const ac = new AbortController();
  const [channelA, channelB] = duplex({ signal: ac.signal });

  ac.abort();

  await assert.rejects(async () => {
    for await (const _ of channelA.readable) {
      assert.fail('Should not reach here');
    }
  }, (err) => err.name === 'AbortError');

  await assert.rejects(async () => {
    for await (const _ of channelB.readable) {
      assert.fail('Should not reach here');
    }
  }, (err) => err.name === 'AbortError');
}

async function testPreAbortedSignal() {
  const reason = new Error('already aborted');
  const channels = duplex({ signal: AbortSignal.abort(reason) });

  for (const { writer, readable } of channels) {
    assert.strictEqual(writer.canWrite, null);
    assert.strictEqual(writer.signal.aborted, true);
    assert.strictEqual(writer.signal.reason, reason);
    await assert.rejects(writer.write('x'), (err) => err === reason);
    await assert.rejects(readable[Symbol.asyncIterator]().next(),
                         (err) => err === reason);
  }

  const [a, b] = channels;
  await assert.rejects(a.close(), (err) => err === reason);
  assert.strictEqual(await b.abort(new Error('late')), undefined);
  assert.strictEqual(await b.close(), undefined);
  assert.strictEqual(b.writer.signal.reason, reason);
}

async function testChannelSurface() {
  const [a, b] = duplex();
  const [c] = duplex();

  assert.deepStrictEqual(Object.keys(a), ['writer', 'readable', 'close', 'abort']);
  assert.deepStrictEqual(Object.getOwnPropertySymbols(a), [Symbol.asyncDispose]);
  assert.notDeepStrictEqual(a, c);
  const copy = { ...a, id: 1 };
  assert.strictEqual(copy.writer, a.writer);
  assert.strictEqual(copy.readable, a.readable);
  assert.strictEqual(copy.close, a.close);
  assert.strictEqual(copy.abort, a.abort);
  assert.strictEqual(typeof copy[Symbol.asyncDispose], 'function');
  assert.strictEqual(copy.id, 1);

  const readableCopy = { ...a.readable };
  assert.strictEqual(typeof readableCopy[Symbol.asyncIterator], 'function');
  assert.strictEqual(typeof readableCopy[Symbol.asyncIterator]().next, 'function');

  let copyClosed = false;
  const origCopyClose = copy.close;
  copy.close = () => {
    copyClosed = true;
    return origCopyClose();
  };
  await copy[Symbol.asyncDispose]();
  assert.strictEqual(copyClosed, true);
  copy.close = origCopyClose;

  for (const key of ['writer', 'readable']) {
    const desc = Object.getOwnPropertyDescriptor(a, key);
    assert.strictEqual(typeof desc.get, 'function');
    assert.strictEqual(desc.set, undefined);
    assert.strictEqual(desc.enumerable, true);
    assert.strictEqual(desc.configurable, true);
  }
  assert.throws(() => { a.writer = c.writer; }, TypeError);
  assert.throws(() => { a.readable = c.readable; }, TypeError);
  assert.notStrictEqual(a.writer, c.writer);
  assert.notStrictEqual(a.readable, c.readable);

  for (const wrap of [Object.seal, Object.freeze]) {
    const [ch, peer] = duplex();
    const altWriter = { ...ch.writer };
    const altReadable = { ...ch.readable };
    const wrapped = new Proxy(wrap(ch), {
      get(t, p, r) {
        if (p === 'writer') return altWriter;
        if (p === 'readable') return altReadable;
        return Reflect.get(t, p, r);
      },
    });
    assert.strictEqual(wrapped.writer, altWriter);
    assert.strictEqual(wrapped.readable, altReadable);
    await ch.close();
    await peer.close();
  }

  const [d, e] = duplex();
  const { writer, readable, close, abort } = d;
  assert.strictEqual(new Proxy(d, {}).writer, writer);
  assert.strictEqual(({ __proto__: d }).readable, readable);
  let proxyClosed = false;
  const proxy = new Proxy(d, {
    get(t, p, r) {
      if (p === 'close') return () => { proxyClosed = true; return close(); };
      return Reflect.get(t, p, r);
    },
  });
  await proxy[Symbol.asyncDispose]();
  assert.strictEqual(proxyClosed, true);
  const { abort: eAbort } = e;
  await eAbort();
  await Promise.resolve().finally(close);
  await abort();
  await b.close();

  const p = push();
  const getIterator = p.readable[Symbol.asyncIterator];
  const it = getIterator();
  const { next, return: ret, throw: thr } = it;
  p.writer.writeSync('ok');
  const first = await next();
  assert.strictEqual(Buffer.concat(first.value).toString(), 'ok');
  assert.strictEqual((await ret(42)).value, 42);
  await assert.rejects(() => thr(new Error('boom')), { message: 'boom' });
}

async function testInstanceMethodOverrides() {
  const p = push();
  const it = p.readable[Symbol.asyncIterator]();
  const [a, b] = duplex();
  assert.strictEqual(Object.getPrototypeOf(a), null);
  for (const obj of [p, p.readable, it]) {
    assert.strictEqual(obj.constructor, undefined);
    const proto = Object.getPrototypeOf(obj);
    if (proto !== null) {
      assert.strictEqual(Object.getPrototypeOf(proto), null);
      assert.strictEqual(Object.isFrozen(proto), true);
    }
  }

  assert.strictEqual(p.readable[Symbol.asyncIterator].name,
                     '[Symbol.asyncIterator]');
  for (const name of ['next', 'return', 'throw']) {
    assert.strictEqual(it[name].name, name);
  }
  const [kCancelConsumer] = Object.getOwnPropertySymbols(it);
  assert.strictEqual(it[kCancelConsumer].name, '[kCancelConsumer]');

  const origReturn = it.return;
  let called = false;
  it.return = function(v) {
    called = true;
    return origReturn.call(this, v);
  };
  const res = await it.return(7);
  assert.strictEqual(called, true);
  assert.strictEqual(res.value, 7);
  assert.strictEqual(res.done, true);

  const origClose = a.close;
  let closeCalled = false;
  a.close = function() {
    closeCalled = true;
    return origClose.call(this);
  };
  await a[Symbol.asyncDispose]();
  await b.close();
  assert.strictEqual(closeCalled, true);

  const origIter = p.readable[Symbol.asyncIterator];
  let iterCalled = false;
  p.readable[Symbol.asyncIterator] = function() {
    iterCalled = true;
    return origIter.call(this);
  };
  p.readable[Symbol.asyncIterator]();
  assert.strictEqual(iterCalled, true);
}

async function testClosePeerCleanupThrows() {
  const [a1, b1] = duplex();
  b1.writer.signal.addEventListener('abort', () => {});
  b1.writer.signal.dispatchEvent = common.mustCall(() => {
    throw new Error('cleanup failed');
  });
  a1.writer.fail(new Error('write failed'));
  await assert.rejects(() => a1.close(), { message: 'write failed' });

  const [a2, b2] = duplex();
  b2.writer.signal.addEventListener('abort', () => {});
  b2.writer.signal.dispatchEvent = common.mustCall(() => {
    throw new Error('cleanup failed');
  });
  await assert.rejects(() => a2.close(), { message: 'cleanup failed' });
}

async function testCloseOrderWithConcurrentReads() {
  const [a, b] = duplex();
  const it = b.readable[Symbol.asyncIterator]();
  a.writer.writeSync('data');
  const order = [];
  const closing = a.close().then(() => order.push('close'));
  const first = it.next().then((r) => {
    assert.strictEqual(Buffer.concat(r.value).toString(), 'data');
    order.push('read 1');
  });
  const end = it.next().then((r) => {
    assert.strictEqual(r.done, true);
    order.push('read 2');
  });
  await Promise.all([closing, first, end]);
  assert.deepStrictEqual(order, ['read 1', 'close', 'read 2']);
  await b.close();
}

async function testConsumerReturnWriterStates() {
  const open = push();
  const openIt = open.readable[Symbol.asyncIterator]();
  await openIt.return();
  assert.strictEqual(open.writer.signal.aborted, true);
  assert.ok(open.writer.signal.reason instanceof TypeError);
  assert.strictEqual(open.writer.signal.reason.code, 'ERR_INVALID_STATE');

  const closed = push();
  closed.writer.endSync();
  const closedIt = closed.readable[Symbol.asyncIterator]();
  await closedIt.return();
  assert.strictEqual(closed.writer.signal.aborted, false);

  const empty = push();
  empty.writer.writeSync('x');
  const emptyEnd = empty.writer.end();
  const emptyIt = empty.readable[Symbol.asyncIterator]();
  assert.strictEqual(Buffer.concat((await emptyIt.next()).value).toString(), 'x');
  await emptyIt.return();
  assert.strictEqual(empty.writer.signal.aborted, false);
  assert.strictEqual(await emptyEnd, 1);

  const busy = push({ budget: 1, backpressure: 'strict' });
  assert.strictEqual(busy.writer.writeSync('a'), true);
  const pendingWrite = busy.writer.write('b');
  const busyEnd = busy.writer.end();
  const busyIt = busy.readable[Symbol.asyncIterator]();
  await busyIt.return();
  assert.strictEqual(busy.writer.signal.aborted, true);
  const reason = busy.writer.signal.reason;
  assert.ok(reason instanceof TypeError);
  assert.strictEqual(reason.code, 'ERR_INVALID_STATE');
  await assert.rejects(() => pendingWrite, (err) => err === reason);
  await assert.rejects(() => busyEnd, (err) => err === reason);

  const failed = push();
  failed.writer.writeSync('unread');
  const failErr = new Error('writer failed');
  failed.writer.fail(failErr);
  const failedIt = failed.readable[Symbol.asyncIterator]();
  await failedIt.return();
  assert.strictEqual(failed.writer.signal.aborted, true);
  assert.strictEqual(failed.writer.signal.reason, failErr);
  assert.strictEqual((await failedIt.next()).done, true);
}

Promise.all([
  testBasicDuplex(),
  testBidirectional(),
  testMultipleWrites(),
  testChannelClose(),
  testConcurrentChannelClose(),
  testWithOptions(),
  testPerChannelOptions(),
  testPerChannelOptionsMapping(),
  testAbortSignal(),
  testWriterEndWithPreAbortedSignal(),
  testEmptyDuplex(),
  testCloseWaitsForDrain(),
  testClosePropagatesWriterFailure(),
  testChannelFail(),
  testAbortSignalBothChannels(),
  testPreAbortedSignal(),
  testChannelSurface(),
  testInstanceMethodOverrides(),
  testClosePeerCleanupThrows(),
  testCloseOrderWithConcurrentReads(),
  testConsumerReturnWriterStates(),
]).then(common.mustCall());
