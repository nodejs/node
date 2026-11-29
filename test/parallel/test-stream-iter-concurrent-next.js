// Flags: --experimental-stream-iter
'use strict';

// Concurrent next() calls on merge() and on transform pipelines are settled
// in order, with no batch delivered twice. return() resolves every pending
// call with the end, and an abort rejects every pending call, and the later
// ones, with the reason.

const common = require('../common');
const assert = require('assert');
const { setImmediate } = require('timers/promises');
const { broadcast, merge, pull, push, share } = require('stream/iter');

const decoder = new TextDecoder();
const label = (result) =>
  (result.done ? 'done' : result.value.map((c) => decoder.decode(c)).join(''));
const settle = (promise) => promise.then(label, (error) => `error ${error.message}`);
function never() {
  return (async function*() {
    yield* [];
    await new Promise(() => {});
  })();
}

async function testOrder() {
  async function* a() { yield 'a1'; await setImmediate(); yield 'a2'; }

  async function* b() { await setImmediate(); yield 'b1'; }

  const merged = merge(a(), b())[Symbol.asyncIterator]();
  const results = await Promise.all([1, 2, 3, 4].map(() => merged.next()));
  assert.deepStrictEqual(results.map(label).sort(),
                         ['a1', 'a2', 'b1', 'done']);
  assert.strictEqual(label(results[3]), 'done');

  const stateful = { async *transform(src) { yield* src; } };
  for (const transform of [(c) => c, stateful]) {
    const it = pull(a(), transform)[Symbol.asyncIterator]();
    const all = await Promise.all([1, 2, 3].map(() => it.next()));
    assert.deepStrictEqual(all.map(label), ['a1', 'a2', 'done']);
  }

  const { writer, readable } = push((c) => c);
  const it = readable[Symbol.asyncIterator]();
  const pending = [it.next(), it.next(), it.next()];
  writer.writeSync('x');
  await setImmediate();
  writer.writeSync('y');
  await setImmediate();
  writer.endSync();
  assert.deepStrictEqual((await Promise.all(pending)).map(label),
                         ['x', 'y', 'done']);
}

// Each factory returns an iterator given a signal.
const factories = {
  'pull': (signal) => pull(never(), (c) => c, { signal }),
  'merge': (signal) => merge(never(), ['x'], { signal }),
  'push': (signal) => push((c) => c, { signal }).readable,
  'broadcast': (signal) => broadcast().broadcast.push((c) => c, { signal }),
  'share': (signal) => share(never()).pull((c) => c, { signal }),
};

async function testReturnAndAbort() {
  for (const [name, create] of Object.entries(factories)) {
    let it = create(new AbortController().signal)[Symbol.asyncIterator]();
    if (name === 'merge') await it.next();
    let pending = [it.next(), it.next(), it.next()];
    await setImmediate();
    assert.deepStrictEqual(await Promise.all([...pending, it.return()].map(settle)),
                           ['done', 'done', 'done', 'done'], name);
    assert.strictEqual(await settle(it.next()), 'done', name);

    const ac = new AbortController();
    it = create(ac.signal)[Symbol.asyncIterator]();
    if (name === 'merge') await it.next();
    pending = [it.next(), it.next(), it.next()];
    await setImmediate();
    ac.abort(new Error('aborted'));
    assert.deepStrictEqual(await Promise.all(pending.map(settle)),
                           ['error aborted', 'error aborted', 'error aborted'],
                           name);
    assert.strictEqual(await settle(it.next()), 'error aborted', name);
  }
}

// A merge that has finished reports the end even if its signal aborts later.
async function testMergeFinishedThenAborted() {
  const ac = new AbortController();
  const it = merge(['x'], { signal: ac.signal })[Symbol.asyncIterator]();
  assert.strictEqual(await settle(it.next()), 'x');
  assert.strictEqual(await settle(it.next()), 'done');
  ac.abort(new Error('aborted'));
  assert.strictEqual(await settle(it.next()), 'done');
}

Promise.all([
  testOrder(),
  testReturnAndAbort(),
  testMergeFinishedThenAborted(),
]).then(common.mustCall());
