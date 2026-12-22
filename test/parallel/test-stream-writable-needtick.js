'use strict';

const common = require('../common');
const assert = require('assert');
const { Writable } = require('stream');

// Verify that synchronous writes on an objectMode Writable without a callback
// or drain do not schedule a spurious process.nextTick(afterWrite).
// Refs: https://github.com/nodejs/node/pull/49966
{
  const w = new Writable({
    objectMode: true,
    write: common.mustCall((chunk, encoding, cb) => {
      cb();
    }, 2),
  });

  const origNextTick = process.nextTick;
  process.nextTick = common.mustNotCall(
    'should not schedule nextTick on objectMode write',
  );
  try {
    w.write({ a: 1 });
    w.write({ a: 2 });
  } finally {
    process.nextTick = origNextTick;
  }

  assert.strictEqual(w._writableState.pendingcb, 0);
}

// Verify that a byte-mode Writable destroyed synchronously during _write()
// defers afterWrite via process.nextTick() rather than decrementing pendingcb
// synchronously.
{
  let nextTickCalls = 0;
  const origNextTick = process.nextTick;
  const w = new Writable({
    write: common.mustCall((chunk, encoding, cb) => {
      w.destroy();
      process.nextTick = (...args) => {
        nextTickCalls++;
        return origNextTick(...args);
      };
      try {
        cb();
      } finally {
        process.nextTick = origNextTick;
      }
      assert.strictEqual(w._writableState.pendingcb, 1);
    }),
  });

  w.write('hello');
  assert.strictEqual(nextTickCalls, 1);
}
