// Flags: --experimental-stream-iter
'use strict';

// return() on the iterator of a push() readable with transforms, of a
// Broadcast push() consumer with transforms or of a Share pull() consumer
// with transforms tears the pipeline down as pull()'s return() does: the
// transforms' signal aborts, a pending next() fulfills with the end at once,
// later next() calls report the end, and no transform receives the flush
// signal (null). Then the writer is cancelled, or the cursor detached.

const common = require('../common');
const assert = require('assert');
const { setImmediate } = require('timers/promises');
const { broadcast, pull, push, share } = require('stream/iter');

function assertDone(result, message) {
  assert.deepStrictEqual({ ...result }, { done: true, value: undefined },
                         message);
}

// An async source whose next() never settles.
function neverSource() {
  return {
    [Symbol.asyncIterator]() {
      return {
        next() { return new Promise(() => {}); },
        async return() { return { done: true }; },
      };
    },
  };
}

// A stateless and a stateful transform recording the flush signal and the
// signal they were given.
function recordingTransforms() {
  const log = { statelessFlush: 0, statefulFlush: 0, signals: [] };
  const stateless = (chunks, { signal }) => {
    log.signals.push(signal);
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
  return { log, transforms: [stateless, stateful] };
}

const cases = {
  'push()'(transforms) {
    const { writer, readable } = push(...transforms);
    return { readable, writer, count: () => 0 };
  },
  'Broadcast push()'(transforms) {
    // The writer is not cancelled: only the consumer stops.
    const { broadcast: bc } = broadcast();
    return {
      readable: bc.push(...transforms),
      count: () => bc.consumerCount,
    };
  },
  'Share pull()'(transforms) {
    const sh = share(neverSource());
    return {
      readable: sh.pull(...transforms),
      count: () => sh.consumerCount,
    };
  },
  'pull()'(transforms) {
    return { readable: pull(neverSource(), ...transforms), count: () => 0 };
  },
};

async function testPendingReturn(name, create) {
  const { log, transforms } = recordingTransforms();
  const { readable, writer, count } = create(transforms);
  const iterator = readable[Symbol.asyncIterator]();
  const pending = iterator.next();
  await setImmediate();
  assert.ok(log.signals.length > 0, name);

  const returned = iterator.return();
  // The cursor is detached, or the writer cancelled, at once.
  assert.strictEqual(count(), 0, name);
  if (writer !== undefined) assert.strictEqual(writer.canWrite, null, name);
  assertDone(await pending, name);
  assertDone(await returned, name);
  assertDone(await iterator.next(), name);
  await setImmediate();
  for (const signal of log.signals) assert.strictEqual(signal.aborted, true);
  assert.strictEqual(log.statelessFlush, 0, name);
  assert.strictEqual(log.statefulFlush, 0, name);
  if (writer !== undefined) {
    assert.strictEqual(writer.signal.aborted, true, name);
    await assert.rejects(writer.write('x'), { name: 'TypeError' });
  }
}

async function testIdleReturn(name, create) {
  const { log, transforms } = recordingTransforms();
  const { readable, writer, count } = create(transforms);
  if (writer !== undefined) writer.writeSync('a');
  const iterator = readable[Symbol.asyncIterator]();
  if (writer !== undefined) {
    const first = await iterator.next();
    assert.strictEqual(first.done, false, name);
  }
  assertDone(await iterator.return(), name);
  assert.strictEqual(count(), 0, name);
  assertDone(await iterator.next(), name);
  await setImmediate();
  assert.strictEqual(log.statelessFlush, 0, name);
  assert.strictEqual(log.statefulFlush, 0, name);
}

// A push() readable whose writer has data and an end pending: return()
// still reports the end without flushing the transforms.
async function testReturnWithBufferedData() {
  const { log, transforms } = recordingTransforms();
  const { writer, readable } = push(...transforms);
  const iterator = readable[Symbol.asyncIterator]();
  const pending = iterator.next();
  await setImmediate();
  const returned = iterator.return();
  writer.writeSync('late');
  assertDone(await pending);
  assertDone(await returned);
  await setImmediate();
  assert.strictEqual(log.statelessFlush, 0);
  assert.strictEqual(log.statefulFlush, 0);
}

(async () => {
  for (const [name, create] of Object.entries(cases)) {
    await testPendingReturn(name, create);
    await testIdleReturn(name, create);
  }
  await testReturnWithBufferedData();
})().then(common.mustCall());
