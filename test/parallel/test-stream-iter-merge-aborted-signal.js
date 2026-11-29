// Flags: --experimental-stream-iter
'use strict';

// merge() with a signal that has already aborted checks it before any
// source is normalized: invalid sources throw nothing, no source is
// converted or opened, and every next() rejects with the abort reason.

const common = require('../common');
const assert = require('assert');
const { from, merge } = require('stream/iter');

const toStreamable = Symbol.for('Stream.toStreamable');
const toAsyncStreamable = Symbol.for('Stream.toAsyncStreamable');

async function testInvalidSourceNotNormalized() {
  const reason = new Error('aborted');
  const signal = AbortSignal.abort(reason);
  // Without the early check, from(42) would throw ERR_INVALID_ARG_TYPE.
  const merged = merge(from('a'), 42, { signal });
  const iterator = merged[Symbol.asyncIterator]();
  for (let i = 0; i < 3; i++) {
    await assert.rejects(iterator.next(), (error) => error === reason);
  }
  // A new iterator rejects too.
  await assert.rejects(merged[Symbol.asyncIterator]().next(),
                       (error) => error === reason);
}

async function testNoSourceTouched() {
  const signal = AbortSignal.abort();
  const touched = common.mustNotCall('source touched');
  const sources = [
    { [Symbol.asyncIterator]: touched },
    { [Symbol.iterator]: touched },
    { [toStreamable]: touched },
    { [toAsyncStreamable]: touched },
  ];
  for (const count of [1, 2, 4]) {
    const iterator = merge(...sources.slice(0, count), { signal })[
      Symbol.asyncIterator]();
    await assert.rejects(iterator.next(), { name: 'AbortError' });
    await assert.rejects(iterator.next(), { name: 'AbortError' });
  }
  // No sources at all.
  await assert.rejects(
    merge({ signal })[Symbol.asyncIterator]().next(), { name: 'AbortError' });
}

async function testForAwait() {
  const signal = AbortSignal.abort();
  await assert.rejects(async () => {
    // eslint-disable-next-line no-unused-vars
    for await (const _ of merge(from('a'), from('b'), { signal })) {
      assert.fail('no batch');
    }
  }, { name: 'AbortError' });
}

async function testReturnAndThrow() {
  const signal = AbortSignal.abort();
  const iterator = merge(from('a'), { signal })[Symbol.asyncIterator]();
  assert.deepStrictEqual({ ...await iterator.return('v') },
                         { done: true, value: 'v' });
  const error = new Error('thrown');
  await assert.rejects(iterator.throw(error), error);
  assert.deepStrictEqual({ ...await iterator.next() },
                         { done: true, value: undefined });
}

// Without an aborted signal, sources are still normalized eagerly.
function testNotAbortedStillValidates() {
  assert.throws(() => merge(from('a'), 42), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(
    () => merge(from('a'), 42, { signal: new AbortController().signal }),
    { code: 'ERR_INVALID_ARG_TYPE' });
}

// Invalid options still throw before the signal is looked at.
function testInvalidOptions() {
  assert.throws(() => merge(from('a'), { signal: 'nope' }),
                { code: 'ERR_INVALID_ARG_TYPE' });
}

(async () => {
  await testInvalidSourceNotNormalized();
  await testNoSourceTouched();
  await testForAwait();
  await testReturnAndThrow();
  testNotAbortedStillValidates();
  testInvalidOptions();
})().then(common.mustCall());
