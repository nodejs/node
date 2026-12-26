'use strict';

// Checks Atomics.waitAsync() with a timeout: a wait resolves when it is
// notified or when its timeout passes. The timer of a notified wait stays
// scheduled until it fires or the process exits.

const common = require('../common');
const assert = require('node:assert');

const ta = new Int32Array(new SharedArrayBuffer(4));
const count = 100;

// A pending wait does not keep the event loop alive.
const keepAlive = setInterval(() => {}, 1000);

const timeout = common.platformTimeout(50);
const notified = [];
for (let i = 0; i < count; i++) {
  // Every other timer is still scheduled when the process exits.
  const ms = i % 2 ? timeout : 2 ** 30;
  const { async, value } = Atomics.waitAsync(ta, 0, 0, ms);
  assert.strictEqual(async, true);
  notified.push(value);
}
assert.strictEqual(Atomics.notify(ta, 0), count);

const { async, value: timedOut } = Atomics.waitAsync(ta, 0, 0, 10);
assert.strictEqual(async, true);

Promise.all([timedOut, ...notified]).then(common.mustCall((results) => {
  assert.strictEqual(results.shift(), 'timed-out');
  assert.deepStrictEqual(results, new Array(count).fill('ok'));

  // Let the timers with the short timeout fire.
  setTimeout(common.mustCall(() => {
    assert.strictEqual(Atomics.notify(ta, 0), 0);
    clearInterval(keepAlive);
  }), timeout * 2);
}));
