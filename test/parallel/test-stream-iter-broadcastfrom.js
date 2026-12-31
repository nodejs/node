// Flags: --experimental-stream-iter
'use strict';

const common = require('../common');
const assert = require('assert');
const {
  Stream, broadcastFrom, broadcastProtocol, from, fromSync, text,
} = require('stream/iter');
const { setImmediate } = require('timers/promises');

function assertIsBroadcast(bc) {
  assert.strictEqual(typeof bc.push, 'function');
  assert.strictEqual(typeof bc.cancel, 'function');
  assert.strictEqual(typeof bc.consumerCount, 'number');
  assert.strictEqual(bc.writer, undefined);
  assert.strictEqual(bc.broadcast, undefined);
}

async function testExport() {
  assert.strictEqual(typeof broadcastFrom, 'function');
  assert.strictEqual(Stream.broadcastFrom, broadcastFrom);
  assert.strictEqual(broadcastFrom.length, 2);
}

async function testSources() {
  async function* gen() {
    yield 'hello';
    yield [' ', 'world'];
  }
  for (const [input, expected] of [
    ['a string', 'a string'],
    [['x', 'y'], 'xy'],
    [from('async'), 'async'],
    [fromSync('sync'), 'sync'],
    [gen(), 'hello world'],
  ]) {
    const bc = broadcastFrom(input);
    assertIsBroadcast(bc);
    const a = bc.push();
    const b = bc.push();
    assert.deepStrictEqual(await Promise.all([text(a), text(b)]),
                           [expected, expected]);
  }
}

async function testProtocol() {
  const options = { budget: 1 };
  const result = { custom: true };
  const input = {
    [broadcastProtocol]: common.mustCall(function(opts) {
      assert.strictEqual(this, input);
      assert.strictEqual(opts, options);
      return result;
    }),
  };
  assert.strictEqual(broadcastFrom(input, options), result);

  for (const bad of [null, undefined, 42, 'str']) {
    assert.throws(() => broadcastFrom({ [broadcastProtocol]() { return bad; } }),
                  { name: 'TypeError', code: 'ERR_INVALID_RETURN_VALUE' });
  }
}

async function testValidation() {
  assert.throws(() => broadcastFrom(42), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => broadcastFrom('a', { budget: -1 }),
                { name: 'TypeError' });
  assert.throws(() => broadcastFrom('a', { budget: 0 }),
                { name: 'RangeError' });
}

async function testSourceError() {
  const error = new Error('source failed');
  async function* gen() {
    yield 'a';
    throw error;
  }
  const bc = broadcastFrom(gen());
  await assert.rejects(text(bc.push()), error);
}

async function testCancelStopsSource() {
  let returned = false;
  let pulls = 0;
  const source = {
    [Symbol.asyncIterator]() {
      return {
        async next() {
          pulls++;
          await setImmediate();
          return { done: false, value: 'chunk' };
        },
        async return() {
          returned = true;
          return { done: true, value: undefined };
        },
      };
    },
  };
  const bc = broadcastFrom(source);
  const iterator = bc.push()[Symbol.asyncIterator]();
  assert.strictEqual((await iterator.next()).done, false);
  bc.cancel();
  await setImmediate();
  await setImmediate();
  assert.strictEqual(returned, true);
  const pullsAtCancel = pulls;
  await setImmediate();
  assert.strictEqual(pulls, pullsAtCancel);
  assert.strictEqual((await iterator.next()).done, true);
}

async function testSignal() {
  const ac = new AbortController();
  const reason = new Error('aborted');
  const { promise: returnCalled, resolve } = Promise.withResolvers();
  async function* gen() {
    try {
      for (;;) {
        yield 'x';
        await setImmediate();
      }
    } finally {
      resolve();
    }
  }
  const bc = broadcastFrom(gen(), { signal: ac.signal });
  const iterator = bc.push()[Symbol.asyncIterator]();
  assert.strictEqual((await iterator.next()).done, false);
  ac.abort(reason);
  await assert.rejects(iterator.next(), reason);
  await returnCalled;
  await assert.rejects(bc.push()[Symbol.asyncIterator]().next(), reason);
}

Promise.all([
  testExport(),
  testSources(),
  testProtocol(),
  testValidation(),
  testSourceError(),
  testCancelStopsSource(),
  testSignal(),
]).then(common.mustCall());
