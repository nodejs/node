// Flags: --experimental-stream-iter
'use strict';

// A cancel() without a reason (or Symbol.dispose) of a Broadcast, Share or
// SyncShare ends its consumers as their return() would: their transforms are
// not flushed (they never receive null), a pending next() fulfills with the
// end, the transforms' signal aborts, and later next() calls report the end.

const common = require('../common');
const assert = require('assert');
const { setImmediate } = require('timers/promises');
const { broadcast, share, shareSync } = require('stream/iter');

const decoder = new TextDecoder();

function assertDone(result, message) {
  assert.deepStrictEqual({ ...result }, { done: true, value: undefined },
                         message);
}

function recordingTransforms() {
  const log = { statelessFlush: 0, statefulFlush: 0, signals: [] };
  const stateless = (chunks, options) => {
    if (options !== undefined) log.signals.push(options.signal);
    if (chunks === null) log.statelessFlush++;
    return chunks;
  };
  const stateful = {
    async *transform(source, { signal }) {
      log.signals.push(signal);
      for await (const chunks of source) {
        if (chunks === null) {
          log.statefulFlush++;
          yield 'flushed';
        } else {
          yield chunks;
        }
      }
    },
  };
  const statefulSync = {
    *transform(source) {
      for (const chunks of source) {
        if (chunks === null) {
          log.statefulFlush++;
          yield 'flushed';
        } else {
          yield chunks;
        }
      }
    },
  };
  return { log, transforms: [stateless, stateful], statefulSync };
}

const asyncCases = {
  broadcast(transforms) {
    const { writer, broadcast: bc } = broadcast();
    writer.writeSync('a');
    return { target: bc, consumer: bc.push(...transforms) };
  },
  share(transforms) {
    async function* source() {
      yield 'a';
      await new Promise(() => {});
    }
    const sh = share(source());
    return { target: sh, consumer: sh.pull(...transforms) };
  },
};

const cancels = {
  'cancel()': (target) => target.cancel(),
  'Symbol.dispose': (target) => target[Symbol.dispose](),
};

async function testPendingNext(name, create, cancel) {
  const { log, transforms } = recordingTransforms();
  const { target, consumer } = create(transforms);
  const iterator = consumer[Symbol.asyncIterator]();
  const first = await iterator.next();
  assert.strictEqual(decoder.decode(first.value[0]), 'a', name);
  const pending = iterator.next();
  await setImmediate();
  cancel(target);
  assert.strictEqual(target.consumerCount, 0, name);
  assertDone(await pending, name);
  assertDone(await iterator.next(), name);
  await setImmediate();
  assert.strictEqual(log.statelessFlush, 0, name);
  assert.strictEqual(log.statefulFlush, 0, name);
  for (const signal of log.signals) assert.strictEqual(signal.aborted, true);
}

async function testIdle(name, create, cancel) {
  const { log, transforms } = recordingTransforms();
  const { target, consumer } = create(transforms);
  const iterator = consumer[Symbol.asyncIterator]();
  const first = await iterator.next();
  assert.strictEqual(first.done, false, name);
  cancel(target);
  assertDone(await iterator.next(), name);
  await setImmediate();
  assert.strictEqual(log.statelessFlush, 0, name);
  assert.strictEqual(log.statefulFlush, 0, name);
}

// Cancelled before the consumer was read: the transforms are not called.
async function testNotStarted(name, create, cancel) {
  const { target, consumer } = create([common.mustNotCall()]);
  cancel(target);
  assertDone(await consumer[Symbol.asyncIterator]().next(), name);
}

// Consumers created after the cancel() call no transform.
async function testCreatedAfter(name, create, cancel) {
  const { target } = create([]);
  cancel(target);
  const consumer = name.startsWith('broadcast') ?
    target.push(common.mustNotCall()) : target.pull(common.mustNotCall());
  assertDone(await consumer[Symbol.asyncIterator]().next(), name);
}

function testShareSync() {
  for (const [name, cancel] of Object.entries(cancels)) {
    const { log, transforms: [stateless], statefulSync } =
      recordingTransforms();
    const sh = shareSync(['a', 'b']);
    const iterator = sh.pull(stateless, statefulSync)[Symbol.iterator]();
    const first = iterator.next();
    assert.strictEqual(decoder.decode(first.value[0]), 'a', name);
    cancel(sh);
    assertDone(iterator.next(), name);
    assertDone(iterator.next(), name);
    assert.strictEqual(log.statelessFlush, 0, name);
    assert.strictEqual(log.statefulFlush, 0, name);

    // Not read before the cancel, and created after it.
    const sh2 = shareSync(['a']);
    const notStarted = sh2.pull(common.mustNotCall());
    cancel(sh2);
    assertDone(notStarted[Symbol.iterator]().next(), name);
    assertDone(sh2.pull(common.mustNotCall())[Symbol.iterator]().next(), name);
  }

  // Cancelled by a transform while the pipeline is running: it ends without
  // the flush signal.
  const log = { flush: 0 };
  const sh = shareSync(['a', 'b']);
  const iterator = sh.pull((chunks) => {
    if (chunks === null) log.flush++;
    else sh.cancel();
    return chunks;
  })[Symbol.iterator]();
  const first = iterator.next();
  assert.strictEqual(decoder.decode(first.value[0]), 'a');
  assertDone(iterator.next());
  assert.strictEqual(log.flush, 0);
}

(async () => {
  for (const [kind, create] of Object.entries(asyncCases)) {
    for (const [cancelName, cancel] of Object.entries(cancels)) {
      const name = `${kind} ${cancelName}`;
      await testPendingNext(name, create, cancel);
      await testIdle(name, create, cancel);
      await testNotStarted(name, create, cancel);
      await testCreatedAfter(name, create, cancel);
    }
  }
  testShareSync();
})().then(common.mustCall());
