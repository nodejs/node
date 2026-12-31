// Flags: --experimental-stream-iter
'use strict';

// A pipe into a broadcast writer closed by Broadcast.cancel() reports the
// reason the writer stopped (the cancel reason, or the TypeError that
// writer.signal aborted with), the same for pipeTo() and pipeToSync(), with
// and without data.

const common = require('../common');
const assert = require('assert');
const { broadcast, pipeTo, pipeToSync } = require('stream/iter');

async function test() {
  for (const reason of [new Error('cancelled'), undefined]) {
    for (const source of [['y'], []]) {
      const a = broadcast();
      a.broadcast.cancel(reason);
      const expected = a.writer.signal.reason;
      if (reason !== undefined) assert.strictEqual(expected, reason);
      await assert.rejects(pipeTo(source, a.writer), (e) => e === expected);

      const b = broadcast();
      b.broadcast.cancel(reason);
      const expectedSync = b.writer.signal.reason;
      assert.throws(() => pipeToSync(source, b.writer),
                    (e) => e === expectedSync);
    }
  }

  // write() and writev() reject with it too.
  const { writer, broadcast: bc } = broadcast();
  const reason = new Error('cancelled');
  bc.cancel(reason);
  await assert.rejects(writer.write('a'), reason);
  await assert.rejects(writer.writev(['a', 'b']), reason);
  assert.strictEqual(writer.writeSync('a'), false);
  assert.strictEqual(writer.writevSync(['a']), false);
}

test().then(common.mustCall());
