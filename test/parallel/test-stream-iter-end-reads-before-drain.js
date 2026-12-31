// Flags: --experimental-stream-iter
'use strict';

// end() settles the pending reads that can report the end before it tells
// the drain waiters that no more data can be written.

const common = require('../common');
const assert = require('assert');
const { setImmediate } = require('timers/promises');
const { broadcast, ondrain } = require('stream/iter');

async function test(useEndSync) {
  const log = [];
  const { writer, broadcast: bc } = broadcast({ budget: 1 });
  const fast = bc.push()[Symbol.asyncIterator]();
  bc.push();  // A consumer that does not read keeps the budget used.
  writer.writeSync('a');
  await fast.next();
  const read = fast.next().then((result) => log.push(`read ${result.done}`));
  const drain = ondrain(writer).then((value) => log.push(`drain ${value}`));
  await setImmediate();
  if (useEndSync) {
    assert.strictEqual(writer.endSync(), -1);
  } else {
    writer.end();
  }
  await Promise.all([read, drain]);
  assert.deepStrictEqual(log, ['read true', 'drain false']);
}

Promise.all([test(false), test(true)]).then(common.mustCall());
