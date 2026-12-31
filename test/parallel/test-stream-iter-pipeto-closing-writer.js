// Flags: --experimental-stream-iter
'use strict';

// pipeTo() and pipeToSync() fail the writer only if it is still open when
// the pipe fails. A writer that is closing because another producer called
// end(), or that is closed or errored, is left to finish, and the pipe
// rejects or throws with the error. A writer that the pipe's own end() left
// closing is still failed by pipeTo().

const common = require('../common');
const assert = require('assert');
const { setImmediate } = require('timers/promises');
const { push, pipeTo, pipeToSync, text } = require('stream/iter');

const closedError = { name: 'TypeError', code: 'ERR_INVALID_STATE' };

function closingWriter() {
  const { writer, readable } = push();
  writer.writeSync('x');
  const ended = writer.end();
  return { writer, readable, ended };
}

async function testPipeToClosing() {
  for (const source of [['y'], []]) {
    const { writer, readable, ended } = closingWriter();
    const piped = pipeTo(source, writer);
    // The reader still gets the data and the end.
    assert.strictEqual(await text(readable), 'x');
    if (source.length > 0) {
      await assert.rejects(piped, closedError);
    } else {
      // end() of a closing writer waits for the drain.
      assert.strictEqual(await piped, 0);
    }
    assert.strictEqual(await ended, 1);
  }
}

async function testPipeToSyncClosing() {
  for (const source of [['y'], []]) {
    const { writer, readable, ended } = closingWriter();
    assert.throws(() => pipeToSync(source, writer), closedError);
    assert.strictEqual(await text(readable), 'x');
    assert.strictEqual(await ended, 1);
  }
}

// A custom writer that is closed for writing is not failed, nor is one
// whose canWrite getter throws.
async function testCustomWriter() {
  const error = new Error('source failed');
  const source = {
    *[Symbol.iterator]() {
      yield 'a';
      throw error;
    },
  };
  let canWrite = true;
  const writer = {
    get canWrite() { return canWrite; },
    writeSync() { canWrite = null; return true; },
    write() { canWrite = null; },
    fail: common.mustNotCall(),
  };
  assert.throws(() => pipeToSync(source, writer), error);
  canWrite = true;
  await assert.rejects(pipeTo(source, writer), error);

  const throwing = {
    get canWrite() { throw new Error('getter'); },
    writeSync() { return true; },
    write() {},
    fail: common.mustNotCall(),
  };
  assert.throws(() => pipeToSync(source, throwing), error);
  await assert.rejects(pipeTo(source, throwing), error);
}

// An open writer is still failed.
async function testOpenWriterFailed() {
  const error = new Error('source failed');
  async function* source() {
    yield 'a';
    throw error;
  }
  const { writer, readable } = push();
  const reading = assert.rejects(text(readable), error);
  await assert.rejects(pipeTo(source(), writer), error);
  await reading;
  assert.strictEqual(writer.signal.reason, error);
}

// The signal aborts while pipeTo() waits for the end() it called: the pipe
// started that drain, so the writer is failed.
async function testOwnEndFailed() {
  const ac = new AbortController();
  const { writer, readable } = push();
  const piped = pipeTo(['y'], writer, { signal: ac.signal });
  await setImmediate();
  assert.strictEqual(writer.canWrite, null);
  const reason = new Error('aborted');
  ac.abort(reason);
  await assert.rejects(piped, reason);
  await assert.rejects(text(readable), reason);
  assert.strictEqual(writer.signal.reason, reason);
}

// failOnIncompleteClose still fails a writer that endSync() left closing.
function testFailOnIncompleteClose() {
  const { writer } = push();
  assert.throws(() => pipeToSync(['y'], writer, { failOnIncompleteClose: true }),
                { code: 'ERR_INVALID_STATE' });
  assert.strictEqual(writer.signal.aborted, true);
}

Promise.all([
  testPipeToClosing(),
  testPipeToSyncClosing(),
  testCustomWriter(),
  testOpenWriterFailed(),
  testOwnEndFailed(),
  testFailOnIncompleteClose(),
]).then(common.mustCall());
