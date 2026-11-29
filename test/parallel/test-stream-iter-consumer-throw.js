// Flags: --experimental-stream-iter
'use strict';

// throw(error) on the iterators of push(), pull(), Broadcast.push(),
// Share.pull() and merge() stops them as return() does and rejects with
// the error, once a pending next() has settled. Later next() calls report
// the end.

const common = require('../common');
const assert = require('assert');
const { setImmediate } = require('timers/promises');
const { broadcast, merge, pull, push, share } = require('stream/iter');

// Each gives an iterable and its writer, which ends it.
function withPush(create) {
  return () => {
    const { writer, readable } = push();
    return { iterable: create(readable), writer };
  };
}

const factories = {
  'push': () => push(),
  'push with transforms': () => push((c) => c),
  'pull': withPush((readable) => pull(readable, (c) => c)),
  'broadcast': () => {
    const { writer, broadcast: bc } = broadcast();
    return { iterable: bc.push(), writer };
  },
  'broadcast with transforms': () => {
    const { writer, broadcast: bc } = broadcast();
    return { iterable: bc.push((c) => c), writer };
  },
  'share': withPush((readable) => share(readable).pull()),
  'share with transforms': withPush((readable) => share(readable).pull((c) => c)),
  'merge': withPush((readable) => merge(readable)),
};

async function testThrow() {
  for (const [name, create] of Object.entries(factories)) {
    for (const withPending of [false, true]) {
      const { iterable, readable, writer } = create();
      const it = (iterable ?? readable)[Symbol.asyncIterator]();
      let pending;
      if (withPending) {
        pending = it.next();
        await setImmediate();
      }
      const error = new Error('thrown');
      const thrown = it.throw(error);
      if (pending !== undefined) {
        // throw() waits for the pending next(), which settles as it would
        // have: with the end, once the writer ends.
        let settled = false;
        thrown.catch(() => { settled = true; });
        await setImmediate();
        assert.strictEqual(settled, false, name);
        writer.endSync();
        assert.strictEqual((await pending).done, true, name);
      }
      await assert.rejects(thrown, (e) => e === error, name);
      assert.strictEqual((await it.next()).done, true, name);
    }
  }
}

// Consumers of a cancelled broadcast or share are not registered, and their
// throw() rejects with the error too.
async function testCancelled() {
  const { broadcast: bc } = broadcast();
  bc.cancel();
  const sh = share(push().readable);
  sh.cancel();
  for (const consumer of [bc.push(), sh.pull()]) {
    const error = new Error('thrown');
    await assert.rejects(consumer[Symbol.asyncIterator]().throw(error),
                         (e) => e === error);
  }
}

// A push() writer sees the consumer stop as by return(), not the thrown
// error.
async function testPushWriter() {
  const { writer, readable } = push();
  const error = new Error('thrown');
  await assert.rejects(readable[Symbol.asyncIterator]().throw(error), error);
  await assert.rejects(writer.write('a'), { code: 'ERR_INVALID_STATE' });
  assert.strictEqual(writer.signal.reason.code, 'ERR_INVALID_STATE');
}

Promise.all([
  testThrow(),
  testCancelled(),
  testPushWriter(),
]).then(common.mustCall());
