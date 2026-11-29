// Flags: --experimental-stream-iter
'use strict';

// A broadcast writer's ondrain() resolves with true once the slowest
// consumer frees budget, pending writes are written as budget frees, and
// consumers of a closing writer that have read everything see the end.

const common = require('../common');
const assert = require('assert');
const { setImmediate } = require('timers/promises');
const { broadcast, ondrain, text } = require('stream/iter');

async function testDrainTrue() {
  const { writer, broadcast: bc } = broadcast({ budget: 2 });
  const fast = bc.push()[Symbol.asyncIterator]();
  const slow = bc.push()[Symbol.asyncIterator]();
  writer.writeSync('abc');
  assert.strictEqual(writer.canWrite, false);
  let drained;
  const drain = ondrain(writer).then((value) => { drained = value; });
  await fast.next();
  await setImmediate();
  // The slowest consumer still holds the budget.
  assert.strictEqual(drained, undefined);
  await slow.next();
  await drain;
  assert.strictEqual(drained, true);
  assert.strictEqual(writer.canWrite, true);
}

async function testPendingWritePromoted() {
  const { writer, broadcast: bc } = broadcast({ budget: 1 });
  const it = bc.push()[Symbol.asyncIterator]();
  writer.writeSync('a');
  let written = false;
  const write = writer.write('b').then(() => { written = true; });
  await setImmediate();
  assert.strictEqual(written, false);
  await it.next();
  await write;
  assert.strictEqual(written, true);
  assert.deepStrictEqual([...(await it.next()).value[0]], [98]);
}

// Each consumer of a closing writer gets the end once it has read all of
// the data, without waiting for the other consumers.
async function testClosingEnd() {
  const { writer, broadcast: bc } = broadcast();
  const first = bc.push();
  const second = bc.push();
  writer.writeSync('hi');
  const end = writer.end();
  assert.strictEqual(await text(first), 'hi');
  assert.strictEqual(await text(second), 'hi');
  assert.strictEqual(await end, 2);
}

Promise.all([
  testDrainTrue(),
  testPendingWritePromoted(),
  testClosingEnd(),
]).then(common.mustCall());
