// Flags: --experimental-stream-iter
'use strict';

// An abort of push()'s signal settles a pull waiting inside a transform:
// it rejects with the reason, as for pull(), Broadcast.push() and
// Share.pull().

const common = require('../common');
const assert = require('assert');
const { setImmediate } = require('timers/promises');
const { push } = require('stream/iter');

async function test() {
  const ac = new AbortController();
  const { writer, readable } = push(
    async (chunks) => {
      await new Promise(() => {});
      return chunks;
    },
    { signal: ac.signal });
  const it = readable[Symbol.asyncIterator]();
  writer.writeSync('a');
  const pending = it.next();
  await setImmediate();
  const reason = new Error('aborted');
  ac.abort(reason);
  await assert.rejects(pending, reason);
  await assert.rejects(it.next(), reason);
  assert.strictEqual(writer.signal.reason, reason);
}

test().then(common.mustCall());
