// Flags: --experimental-stream-iter
'use strict';

// Broadcast.cancel() settles a closing writer the same way whether its
// consumers have transforms or not: the pending writes reject, end()
// rejects because buffered data was discarded, and writer.signal aborts.
// Stopping a consumer's transforms detaches it during the cancel, which
// must not close the writer as if all its data had been delivered.

const common = require('../common');
const assert = require('assert');
const { setImmediate } = require('timers/promises');
const { broadcast } = require('stream/iter');

async function check(name, transforms, reason) {
  const { writer, broadcast: bc } = broadcast({ budget: 1 });
  const it = bc.push(...transforms)[Symbol.asyncIterator]();
  await writer.write('a');
  await it.next();
  writer.writeSync('b');
  const write = writer.write('c');
  const end = writer.end();
  const { signal } = writer;

  bc.cancel(reason);

  const expected = reason ?? {
    code: 'ERR_INVALID_STATE',
    name: 'TypeError',
  };
  await assert.rejects(write, expected, name);
  await assert.rejects(end, expected, name);
  assert.strictEqual(signal.aborted, true, name);
  if (reason !== undefined) assert.strictEqual(signal.reason, reason, name);
  await assert.rejects(writer.end(), expected, name);
  await setImmediate();
}

async function test() {
  const identity = (c) => c;
  await check('raw, no reason', []);
  await check('transformed, no reason', [identity]);
  await check('raw, reason', [], new Error('raw'));
  await check('transformed, reason', [identity], new Error('transformed'));
}

test().then(common.mustCall());
