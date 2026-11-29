// Flags: --experimental-stream-iter
'use strict';

// return() on a merge() iterator while a next() is pending fulfills the
// pending next() with { done: true, value: undefined } at once, and calls
// return() on the sources without waiting for it to settle, also for a
// source suspended in an await. throw() waits for the pending next(), so a
// return() made while it waits does the same, and the throw() then rejects
// with its argument.

const common = require('../common');
const assert = require('assert');
const { setImmediate } = require('timers/promises');
const { from, merge } = require('stream/iter');

const done = { done: true, value: undefined };

// An async generator that never finishes an await: return() called on it
// while suspended there does not settle.
function hanging(log, name) {
  return {
    // eslint-disable-next-line require-yield
    async *[Symbol.asyncIterator]() {
      try {
        log.push(`${name} started`);
        await new Promise(() => {});
      } finally {
        log.push(`${name} finally`);
      }
    },
  };
}

// A source whose return() never settles, and records being called.
function neverReturning(log, name) {
  return {
    [Symbol.asyncIterator]() {
      return {
        next() { return new Promise(() => {}); },
        return() {
          log.push(`${name} return`);
          return new Promise(() => {});
        },
      };
    },
  };
}

const variants = {
  'one source': (log) => [neverReturning(log, 'a')],
  'one source with a signal': (log) => [
    neverReturning(log, 'a'), { signal: new AbortController().signal }],
  'two sources': (log) => [neverReturning(log, 'a'), neverReturning(log, 'b')],
  'two sources with a signal': (log) => [
    neverReturning(log, 'a'), neverReturning(log, 'b'),
    { signal: new AbortController().signal }],
  'generator sources': (log) => [hanging(log, 'a'), hanging(log, 'b')],
  'one generator source': (log) => [hanging(log, 'a')],
};

async function testReturnWithPendingNext() {
  for (const name in variants) {
    const log = [];
    const iterator = merge(...variants[name](log))[Symbol.asyncIterator]();
    const pending = iterator.next();
    await setImmediate();
    const returned = iterator.return('value');
    assert.deepStrictEqual({ ...await pending }, done, name);
    assert.deepStrictEqual({ ...await returned },
                           { done: true, value: 'value' }, name);
    assert.deepStrictEqual({ ...await iterator.next() }, done, name);
    // The sources' return() was called (sources that are not generators
    // record it).
    for (const entry of log) {
      assert.match(entry, /^[ab] (started|return)$/, name);
    }
    if (!name.includes('generator')) {
      assert.ok(log.includes('a return'), name);
    }
  }
}

async function testThrowWithPendingNext() {
  for (const name in variants) {
    const log = [];
    const iterator = merge(...variants[name](log))[Symbol.asyncIterator]();
    const pending = iterator.next();
    await setImmediate();
    const error = new Error('thrown');
    const thrown = iterator.throw(error);
    let settled = false;
    for (const promise of [pending, thrown]) {
      Promise.allSettled([promise]).then(common.mustCall(() => {
        settled = true;
      }));
    }
    await setImmediate();
    assert.strictEqual(settled, false, name);
    const returned = iterator.return();
    assert.deepStrictEqual({ ...await pending }, done, name);
    await assert.rejects(thrown, error, name);
    assert.deepStrictEqual({ ...await returned }, done, name);
    assert.deepStrictEqual({ ...await iterator.next() }, done, name);
  }
}

// Several pending next() calls all end.
async function testSeveralPendingNexts() {
  const log = [];
  const iterator = merge(neverReturning(log, 'a'), from('x'))[
    Symbol.asyncIterator]();
  const first = await iterator.next();
  assert.strictEqual(first.done, false);
  const pending = [iterator.next(), iterator.next()];
  await setImmediate();
  await iterator.return();
  for (const result of await Promise.all(pending)) {
    assert.deepStrictEqual({ ...result }, done);
  }
  assert.deepStrictEqual(log, ['a return']);
}

// A source that settles after the merge has stopped is ignored.
async function testLateSourceResultIgnored() {
  const { promise, resolve } = Promise.withResolvers();
  let returns = 0;
  const source = {
    [Symbol.asyncIterator]() {
      return {
        next: () => promise,
        return() {
          returns++;
          return Promise.resolve({ done: true });
        },
      };
    },
  };
  for (const sources of [[source], [source, neverReturning([], 'b')]]) {
    const iterator = merge(...sources)[Symbol.asyncIterator]();
    const pending = iterator.next();
    await setImmediate();
    await iterator.return();
    assert.deepStrictEqual({ ...await pending }, done);
  }
  assert.strictEqual(returns, 2);
  resolve({ done: false, value: [new Uint8Array(1)] });
  await setImmediate();
}

// Without a pending next(), return() still waits for the sources' return().
async function testReturnWithoutPendingNext() {
  let closed = false;
  const source = {
    [Symbol.asyncIterator]() {
      return {
        next: () => Promise.resolve({ done: false, value: [new Uint8Array(1)] }),
        async return() {
          await setImmediate();
          closed = true;
          return { done: true };
        },
      };
    },
  };
  for (const sources of [[source], [source, from('x')]]) {
    closed = false;
    const iterator = merge(...sources)[Symbol.asyncIterator]();
    await iterator.next();
    await iterator.return();
    assert.strictEqual(closed, true);
  }
}

Promise.all([
  testReturnWithPendingNext(),
  testThrowWithPendingNext(),
  testSeveralPendingNexts(),
  testLateSourceResultIgnored(),
  testReturnWithoutPendingNext(),
]).then(common.mustCall());
