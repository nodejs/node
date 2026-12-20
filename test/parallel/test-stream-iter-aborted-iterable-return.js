// Flags: --experimental-stream-iter
'use strict';

// The iterable returned for a signal that has already aborted rejects every
// next() call with the abort reason until return() or throw() is called:
// return() then resolves with the end, throw() rejects with its argument,
// and later next() calls report the end. Also from()'s iterator: a throw()
// waiting behind a pending next() when return() is called rejects, and a
// second return() does not close the input again.

const common = require('../common');
const assert = require('assert');
const { setImmediate } = require('timers/promises');
const { broadcast, from, merge, pull, share } = require('stream/iter');

const factories = {
  'pull': (signal) => pull(['a'], (c) => c, { signal }),
  'pull without transforms': (signal) => pull(['a'], { signal }),
  'merge': (signal) => merge(['a'], { signal }),
  'broadcast': (signal) => broadcast().broadcast.push({ signal }),
  'broadcast with transforms': (signal) =>
    broadcast().broadcast.push((c) => c, { signal }),
  'share': (signal) => share(['a']).pull({ signal }),
  'share with transforms': (signal) => share(['a']).pull((c) => c, { signal }),
};

async function testAborted() {
  const reason = new Error('aborted');
  const signal = AbortSignal.abort(reason);
  for (const [name, create] of Object.entries(factories)) {
    let it = create(signal)[Symbol.asyncIterator]();
    await assert.rejects(it.next(), reason, name);
    await assert.rejects(it.next(), reason, name);
    assert.deepStrictEqual({ ...await it.return('v') },
                           { done: true, value: 'v' }, name);
    assert.strictEqual((await it.next()).done, true, name);

    it = create(signal)[Symbol.asyncIterator]();
    const error = new Error('thrown');
    await assert.rejects(it.throw(error), error, name);
    assert.strictEqual((await it.next()).done, true, name);
  }
}

async function testFromQueuedThrow() {
  let closes = 0;
  let release;
  const gate = new Promise((resolve) => { release = resolve; });
  const source = {
    [Symbol.asyncIterator]() {
      return {
        next: () => gate.then(() => ({ done: false, value: 'a' })),
        return: async () => { closes++; return { done: true }; },
      };
    },
  };
  // A nested promise keeps next() pending.
  const it = from({ async *[Symbol.asyncIterator]() { yield gate; } })[
    Symbol.asyncIterator]();
  const pending = it.next();
  await setImmediate();
  const error = new Error('thrown');
  const thrown = it.throw(error);
  const returned = it.return();
  assert.strictEqual((await pending).done, true);
  await assert.rejects(thrown, error);
  assert.strictEqual((await returned).done, true);
  assert.strictEqual((await it.return()).done, true);
  assert.strictEqual((await it.next()).done, true);
  release();

  const it2 = from(source)[Symbol.asyncIterator]();
  release();
  await it2.next();
  await it2.return();
  await it2.return();
  assert.strictEqual(closes, 1);
}

// throw() rejects with its argument, not with an error closing the input.
async function testFromThrowCloseError() {
  const source = {
    [Symbol.asyncIterator]() {
      return {
        next: async () => ({ done: false, value: 'a' }),
        return: async () => { throw new Error('close failed'); },
      };
    },
  };
  const it = from(source)[Symbol.asyncIterator]();
  await it.next();
  const error = new Error('thrown');
  await assert.rejects(it.throw(error), error);
  const second = new Error('second');
  await assert.rejects(it.throw(second), second);
}

Promise.all([
  testAborted(),
  testFromQueuedThrow(),
  testFromThrowCloseError(),
]).then(common.mustCall());
