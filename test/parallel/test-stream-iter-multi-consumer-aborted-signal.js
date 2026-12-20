// Flags: --experimental-stream-iter
'use strict';

// broadcastFrom(), Broadcast.from() and share() convert their options and
// check for an already aborted signal before converting their input: with an
// aborted signal they return a cancelled Broadcast or Share without
// normalizing the input (so an invalid input does not throw), and its
// consumers reject with the abort reason. shareSync() converts its options
// before its input too.

const common = require('../common');
const assert = require('assert');
const {
  Broadcast,
  broadcastFrom,
  share,
  shareSync,
} = require('stream/iter');

// An input whose conversion would be observable.
const touched = {
  get [Symbol.asyncIterator]() { return common.mustNotCall()(); },
  get [Symbol.iterator]() { return common.mustNotCall()(); },
  [Symbol.for('Stream.toAsyncStreamable')]: common.mustNotCall(),
  [Symbol.for('Stream.toStreamable')]: common.mustNotCall(),
};

(async () => {
  for (const input of [42, touched]) {
    const reason = new Error('aborted');
    const signal = AbortSignal.abort(reason);

    const bc = broadcastFrom(input, { signal });
    assert.strictEqual(bc.consumerCount, 0);
    await assert.rejects(bc.push()[Symbol.asyncIterator]().next(), reason);
    await assert.rejects(
      bc.push(common.mustNotCall())[Symbol.asyncIterator]().next(), reason);

    const { writer, broadcast: fromBc } = Broadcast.from(input, { signal });
    await assert.rejects(fromBc.push()[Symbol.asyncIterator]().next(), reason);
    assert.strictEqual(writer.signal.reason, reason);
    await assert.rejects(writer.write('x'), reason);

    const sh = share(input, { signal });
    assert.strictEqual(sh.consumerCount, 0);
    await assert.rejects(sh.pull()[Symbol.asyncIterator]().next(), reason);
    await assert.rejects(
      sh.pull(common.mustNotCall())[Symbol.asyncIterator]().next(), reason);
  }

  // The options are still validated.
  const signal = AbortSignal.abort();
  assert.throws(() => broadcastFrom(42, { signal, budget: 0 }),
                { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => share(42, { signal, budget: 0 }),
                { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => broadcastFrom(42, { signal, backpressure: 'bad' }),
                { code: 'ERR_INVALID_ARG_VALUE' });

  // Invalid options are reported before an invalid input.
  assert.throws(() => broadcastFrom(42, { backpressure: 'bad' }),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => share(42, { backpressure: 'bad' }),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => shareSync(42, { backpressure: 'bad' }),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(() => shareSync(42, { budget: 0 }),
                { code: 'ERR_OUT_OF_RANGE' });

  // Without an aborted signal, an invalid input still throws.
  assert.throws(() => broadcastFrom(42), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => share(42), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => shareSync(42), { code: 'ERR_INVALID_ARG_TYPE' });
})().then(common.mustCall());
