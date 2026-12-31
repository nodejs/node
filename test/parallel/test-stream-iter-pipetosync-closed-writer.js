// Flags: --experimental-stream-iter
'use strict';

// pipeToSync() into a writer that refuses a write because it is closed (or
// closing) throws a TypeError saying so, rather than a RangeError about the
// byte budget. A writer that has stopped still throws its stop reason, and a
// writer that is open gets the RangeError. canWrite is read only once a
// write was refused.

const common = require('../common');
const assert = require('assert');
const { fromSync, pipeToSync, push } = require('stream/iter');

const closedError = {
  name: 'TypeError',
  code: 'ERR_INVALID_STATE',
  message: 'Invalid state: Writer is closed',
};

// A closed push() writer.
{
  const { writer } = push();
  writer.endSync();
  assert.throws(() => pipeToSync(fromSync('x'), writer), closedError);
}

// A closing push() writer: end() is waiting for buffered data.
{
  const { writer } = push();
  writer.writeSync('buffered');
  assert.strictEqual(writer.endSync(), -1);
  assert.throws(() => pipeToSync(fromSync('x'), writer), closedError);
}

// A custom writer: canWrite is read only after the write was refused, and
// again by the error steps, which do not fail a writer that is closed.
{
  const log = [];
  const writer = {
    writeSync: common.mustCall(() => {
      log.push('writeSync');
      return false;
    }),
    get canWrite() {
      log.push('canWrite');
      return null;
    },
    fail: common.mustNotCall(),
  };
  assert.throws(() => pipeToSync(fromSync('x'), writer), closedError);
  assert.deepStrictEqual(log, ['writeSync', 'canWrite', 'canWrite']);
}

// preventFail: not failed.
{
  const writer = {
    writeSync: () => false,
    canWrite: null,
    fail: common.mustNotCall(),
  };
  assert.throws(() => pipeToSync(fromSync('x'), writer, { preventFail: true }),
                closedError);
}

// The stop reason takes precedence.
{
  const { writer } = push();
  const reason = new Error('failed');
  writer.fail(reason);
  assert.throws(() => pipeToSync(fromSync('x'), writer),
                (error) => error === reason);
}

// An open writer whose budget is exhausted gets the RangeError.
{
  for (const canWrite of [false, true, undefined]) {
    assert.throws(() => pipeToSync(fromSync('x'), {
      writeSync: () => false,
      canWrite,
    }), { name: 'RangeError', code: 'ERR_OUT_OF_RANGE' });
  }
}

// A successful pipe does not read canWrite.
{
  const writer = {
    writeSync: () => true,
    get canWrite() { return common.mustNotCall()(); },
  };
  assert.strictEqual(pipeToSync(fromSync('abc'), writer), 3);
}
