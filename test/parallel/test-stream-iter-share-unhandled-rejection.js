// Flags: --experimental-stream-iter
'use strict';

// The promise a Share consumer's next() returns is not marked as handled:
// when it rejects, with the source's error or the reason given to
// cancel(), and nothing handles it, the rejection is reported.

const common = require('../common');
const assert = require('assert');
const { share } = require('stream/iter');

const reasons = [new Error('cancelled'), new Error('source failed')];
const reported = [];
process.on('unhandledRejection', common.mustCall((reason) => {
  reported.push(reason);
}, reasons.length));
process.on('exit', () => {
  assert.deepStrictEqual(reported, reasons);
});

// A next() waiting for the source, rejected by cancel(reason).
{
  const sh = share((async function*() {
    yield* [];
    await new Promise(() => {});
  })());
  sh.pull()[Symbol.asyncIterator]().next();
  sh.cancel(reasons[0]);
}

// A next() waiting for the source, rejected by the source's error.
{
  let fail;
  const sh = share((async function*() {
    yield* [];
    await new Promise((resolve, reject) => { fail = reject; });
  })());
  sh.pull()[Symbol.asyncIterator]().next();
  setImmediate(() => fail(reasons[1]));
}
