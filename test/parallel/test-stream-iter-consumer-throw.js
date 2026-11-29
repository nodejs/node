// Flags: --experimental-stream-iter
'use strict';

// throw(error) on the iterators of push(), pull(), Broadcast.push(),
// Share.pull() and merge() stops them as return() does and rejects with
// the error. Later next() calls report the end. SyncShare.pull() consumers
// stop and throw the error.

const common = require('../common');
const assert = require('assert');
const { setImmediate } = require('timers/promises');
const {
  broadcast, merge, pull, push, share, shareSync,
} = require('stream/iter');

const factories = {
  'push': () => push().readable,
  'push with transforms': () => push((c) => c).readable,
  'pull': () => pull(push().readable, (c) => c),
  'broadcast': () => broadcast().broadcast.push(),
  'broadcast with transforms': () => broadcast().broadcast.push((c) => c),
  'share': () => share(push().readable).pull(),
  'share with transforms': () => share(push().readable).pull((c) => c),
  'merge': () => merge(push().readable),
};

async function testThrow() {
  for (const [name, create] of Object.entries(factories)) {
    for (const withPending of [false, true]) {
      const it = create()[Symbol.asyncIterator]();
      let pending;
      if (withPending) {
        pending = it.next();
        pending.catch(() => {});
        await setImmediate();
      }
      const error = new Error('thrown');
      await assert.rejects(it.throw(error), (e) => e === error, name);
      if (pending !== undefined) {
        // A pending next() is settled.
        await pending.then(
          (result) => assert.strictEqual(result.done, true, name),
          (e) => assert.strictEqual(e, error, name));
      }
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

// The consumers of a SyncShare stop and throw the error, also when they are
// delegated to by yield*, so that the delegating generator does not resume.
function testSync() {
  function* source() {
    for (let i = 0; i < 4; i++) yield 'x';
  }
  const consumers = {
    'shareSync': (sh) => sh.pull(),
    'shareSync with transforms': (sh) => sh.pull((c) => c),
  };
  for (const [name, create] of Object.entries(consumers)) {
    const sh = shareSync(source());
    const other = sh.pull()[Symbol.iterator]();
    const it = create(sh)[Symbol.iterator]();
    assert.strictEqual(it.next().done, false, name);
    const error = new Error('thrown');
    assert.throws(() => it.throw(error), (e) => e === error, name);
    assert.strictEqual(it.next().done, true, name);
    // The other consumer still reads all the data.
    let count = 0;
    while (!other.next().done) count++;
    assert.strictEqual(count, 4, name);

    const delegating = (function*() {
      yield* create(shareSync(source()));
      assert.fail(`${name}: the generator resumed`);
    })();
    delegating.next();
    assert.throws(() => delegating.throw(error), (e) => e === error, name);
  }

  // A consumer of a cancelled SyncShare throws the error too.
  const sh = shareSync(source());
  sh.cancel();
  const error = new Error('thrown');
  assert.throws(() => sh.pull()[Symbol.iterator]().throw(error),
                (e) => e === error);
}

// A push() writer sees the thrown error.
async function testPushWriter() {
  const { writer, readable } = push();
  const error = new Error('thrown');
  await assert.rejects(readable[Symbol.asyncIterator]().throw(error), error);
  await assert.rejects(writer.write('a'), error);
  assert.strictEqual(writer.signal.reason, error);
}

testSync();

Promise.all([
  testThrow(),
  testCancelled(),
  testPushWriter(),
]).then(common.mustCall());
