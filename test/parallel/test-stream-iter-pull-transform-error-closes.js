// Flags: --experimental-stream-iter
'use strict';

// A transform that throws in pull() or pullSync() closes the source and the
// stateful transforms upstream of it.

const common = require('../common');
const assert = require('assert');
const { setImmediate } = require('timers/promises');
const { pull, pullSync, push, text, textSync } = require('stream/iter');

const fail = () => { throw new Error('transform failed'); };

async function testPushSource() {
  const { writer, readable } = push({ budget: 1 });
  writer.writeSync('a');
  await assert.rejects(text(pull(readable, fail)), { message: 'transform failed' });
  // The source was closed: the writer was cancelled.
  assert.strictEqual(writer.signal.aborted, true);
  assert.strictEqual(writer.canWrite, null);
}

async function testAsync() {
  const log = [];
  async function* source() {
    try {
      yield 'a';
      yield 'b';
    } finally {
      log.push('source');
    }
  }
  const stateful = {
    async *transform(input) {
      try {
        for await (const batch of input) yield batch;
      } finally {
        log.push('stateful');
      }
    },
  };
  await assert.rejects(text(pull(source(), stateful, fail)),
                       { message: 'transform failed' });
  await setImmediate();
  assert.deepStrictEqual(log.sort(), ['source', 'stateful']);
}

function testSync() {
  const log = [];
  function* source() {
    try {
      yield 'a';
      yield 'b';
    } finally {
      log.push('source');
    }
  }
  const stateful = {
    *transform(input) {
      try {
        yield* input;
      } finally {
        log.push('stateful');
      }
    },
  };
  assert.throws(() => textSync(pullSync(source(), stateful, fail)),
                { message: 'transform failed' });
  assert.deepStrictEqual(log, ['source', 'stateful']);
}

Promise.all([
  testPushSource(),
  testAsync(),
  testSync(),
]).then(common.mustCall());
