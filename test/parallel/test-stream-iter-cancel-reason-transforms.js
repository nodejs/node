// Flags: --experimental-stream-iter
'use strict';

// Broadcast.cancel(reason) and Share.cancel(reason) stop a consumer with
// transforms as an abort of its signal does: the transforms' signal aborts
// with the reason, the stateful transforms are closed, and the pending and
// later reads reject with the reason, whether or not a read is pending.

const common = require('../common');
const assert = require('assert');
const { setImmediate } = require('timers/promises');
const { broadcast, share } = require('stream/iter');

function never() {
  return (async function*() { yield* []; await new Promise(() => {}); })();
}

async function check(name, create) {
  for (const withPending of [true, false]) {
    let signal;
    let closed = false;
    const stateful = {
      async *transform(src, options) {
        signal = options.signal;
        try {
          for await (const batch of src) yield batch;
        } finally {
          closed = true;
        }
      },
    };
    const { consumer, cancel, start } = create(stateful);
    const it = consumer[Symbol.asyncIterator]();
    let pending;
    if (withPending) {
      pending = it.next();
    } else {
      start();
      await it.next();
    }
    await setImmediate();
    const reason = new Error('cancelled');
    cancel(reason);
    if (pending) await assert.rejects(pending, reason, name);
    await assert.rejects(it.next(), reason, name);
    await setImmediate();
    assert.strictEqual(signal.reason, reason, name);
    assert.strictEqual(closed, true, name);
  }
}

async function test() {
  await check('broadcast', (stateful) => {
    const { writer, broadcast: bc } = broadcast();
    return {
      consumer: bc.push(stateful, (c) => c),
      cancel: (reason) => bc.cancel(reason),
      start: () => writer.writeSync('a'),
    };
  });
  await check('share', (stateful) => {
    let started = false;
    const sh = share({
      async *[Symbol.asyncIterator]() {
        if (started) yield 'a';
        yield* never();
      },
    });
    return {
      consumer: sh.pull(stateful, (c) => c),
      cancel: (reason) => sh.cancel(reason),
      start: () => { started = true; },
    };
  });
}

test().then(common.mustCall());
