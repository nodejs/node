// Flags: --experimental-stream-iter
'use strict';

// When pull()'s iterator is returned, or its signal aborts, while a pull is
// pending, the iterators of the stateful transforms and then the source's
// are closed, outermost first, each of them even if the layer outside it
// does not close it.

const common = require('../common');
const assert = require('assert');
const { setImmediate } = require('timers/promises');
const { pull, push } = require('stream/iter');

function create(log, signal) {
  const source = {
    [Symbol.asyncIterator]() {
      return {
        next: () => new Promise(() => {}),
        return: async () => { log.push('source'); return { done: true }; },
      };
    },
  };
  // A transform whose iterator does not close its input.
  const transform = (name) => ({
    transform(input) {
      const it = input[Symbol.asyncIterator]();
      return {
        [Symbol.asyncIterator]() { return this; },
        next: () => it.next(),
        return: async () => { log.push(name); return { done: true }; },
      };
    },
  });
  const args = [source, transform('inner'), (c) => c, transform('outer')];
  if (signal) args.push({ signal });
  return pull(...args)[Symbol.asyncIterator]();
}

async function testReturn() {
  const log = [];
  const it = create(log);
  const pending = it.next();
  await setImmediate();
  await it.return();
  assert.strictEqual((await pending).done, true);
  await setImmediate();
  assert.deepStrictEqual(log, ['outer', 'inner', 'source']);
}

async function testAbort() {
  const log = [];
  const ac = new AbortController();
  const it = create(log, ac.signal);
  const pending = it.next();
  await setImmediate();
  const reason = new Error('aborted');
  ac.abort(reason);
  await assert.rejects(pending, reason);
  await setImmediate();
  assert.deepStrictEqual(log, ['outer', 'inner', 'source']);
}

// A stateful transform upstream of a stateless one that never settles is
// closed too, when push()'s signal aborts.
async function testPushAbort() {
  const ac = new AbortController();
  let finished = false;
  const { writer, readable } = push(
    { async *transform(src) { try { yield* src; } finally { finished = true; } } },
    () => new Promise(() => {}),
    { signal: ac.signal });
  const it = readable[Symbol.asyncIterator]();
  writer.writeSync('a');
  const pending = it.next();
  await setImmediate();
  const reason = new Error('aborted');
  ac.abort(reason);
  await assert.rejects(pending, reason);
  await setImmediate();
  assert.strictEqual(finished, true);
}

Promise.all([testReturn(), testAbort(), testPushAbort()])
  .then(common.mustCall());
