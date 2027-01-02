'use strict';

const common = require('../common');
const assert = require('assert');
const { Readable, PassThrough } = require('stream');

// Legacy readers mark themselves destroyed before pushing EOF. A consumer
// paused by backpressure still needs to drain the last buffered chunk.
for (const Stream of [Readable, PassThrough]) {
  const r = new Stream({ read() {} });
  r.pause();
  r.on('data', common.mustCall((chunk) => {
    assert.strictEqual(chunk.toString(), 'hello');
  }));
  r.on('end', common.mustCall(() => {
    assert.strictEqual(r.readableLength, 0);
    assert.strictEqual(r.destroyed, true);
  }));
  r.push('hello');
  r.destroyed = true;
  r.push(null);
  assert.strictEqual(r.resume(), r);
}

// An actual destroy must still block resume, even before _destroy finishes.
for (const asyncDestroy of [true, false]) {
  const r = new Readable({
    read() {},
    destroy(err, cb) {
      if (asyncDestroy) {
        setImmediate(cb, err);
      } else {
        cb(err);
      }
    },
  });
  r.pause();
  r.push('buffered');
  r.push(null);
  r.destroy();
  r.destroyed = true;
  r.on('resume', common.mustNotCall());
  r.on('data', common.mustNotCall());
  r.on('end', common.mustNotCall());
  assert.strictEqual(r.resume(), r);
}

// Marking the stream alone must not start reading again before EOF.
{
  const r = new Readable({ read: common.mustNotCall() });
  r.pause();
  r.push('buffered');
  r.destroyed = true;
  r.on('resume', common.mustNotCall());
  r.on('data', common.mustNotCall());
  r.resume();
  assert.strictEqual(r.readableLength, 8);
}
