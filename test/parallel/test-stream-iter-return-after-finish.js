// Flags: --experimental-stream-iter
'use strict';

// return() on a pipeline that has already finished normally does not abort
// the transforms' signal.

const common = require('../common');
const assert = require('assert');
const { broadcast, pull, push, share } = require('stream/iter');

async function check(name, iterable, getSignal) {
  const it = iterable[Symbol.asyncIterator]();
  while (!(await it.next()).done);
  await it.return();
  assert.strictEqual(getSignal().aborted, false, name);
}

async function test() {
  let signal;
  const stateless = (chunks, options) => { signal = options.signal; return chunks; };
  const stateful = {
    async *transform(src, options) { signal = options.signal; yield* src; },
  };
  for (const transform of [stateless, stateful]) {
    await check('pull', pull(['a'], transform), () => signal);

    const { writer, readable } = push(transform);
    writer.writeSync('a');
    writer.endSync();
    await check('push', readable, () => signal);

    const { writer: bw, broadcast: bc } = broadcast();
    const consumer = bc.push(transform);
    bw.writeSync('a');
    bw.endSync();
    await check('broadcast', consumer, () => signal);

    await check('share', share(['a']).pull(transform), () => signal);
  }
}

test().then(common.mustCall());
