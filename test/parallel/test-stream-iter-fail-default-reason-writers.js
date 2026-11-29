// Flags: --experimental-stream-iter
'use strict';

// fail() with no reason (or undefined, or through Symbol.dispose and
// Symbol.asyncDispose) on the writer of fromWritable() and of
// filehandle.writer() fails it with an AbortError, as for push() writers:
// pending and later writes, and end(), reject with that same error, and the
// Writable is destroyed with it. Explicit falsy reasons are kept as given.
// (The QUIC stream writer is covered by
// test-quic-stream-writer-fail-default-reason.mjs.)

const common = require('../common');
const assert = require('assert');
const path = require('path');
const { Writable } = require('stream');
const { open } = require('fs/promises');
const tmpdir = require('../common/tmpdir');
const { fromWritable } = require('stream/iter');

tmpdir.refresh();

const failures = {
  'fail()': (writer) => writer.fail(),
  'fail(undefined)': (writer) => writer.fail(undefined),
  'Symbol.dispose': (writer) => writer[Symbol.dispose](),
  'Symbol.asyncDispose': (writer) => writer[Symbol.asyncDispose](),
};

async function checkFailed(name, writer, pendingWrite) {
  let failure;
  await assert.rejects(writer.write('more'), (error) => {
    failure = error;
    return error.name === 'AbortError';
  }, name);
  if (pendingWrite !== undefined) {
    await assert.rejects(pendingWrite, (error) => error === failure, name);
  }
  await assert.rejects(writer.writev(['more']), (error) => error === failure,
                       name);
  await assert.rejects(writer.end(), (error) => error === failure, name);
  assert.strictEqual(writer.writeSync('more'), false, name);
  assert.strictEqual(writer.endSync(), -1, name);
  // Failing again does not change the error.
  writer.fail(new Error('later'));
  await assert.rejects(writer.write('more'), (error) => error === failure,
                       name);
  return failure;
}

async function testFromWritable() {
  for (const name in failures) {
    let destroyedWith;
    const writable = new Writable({
      highWaterMark: 1,
      write(chunk, encoding, callback) {
        // Never calls back: later writes stay pending.
      },
    });
    writable.on('error', common.mustCall((error) => {
      destroyedWith = error;
    }));
    const writer = fromWritable(writable, { backpressure: 'unbounded' });
    await writer.write('a');
    const pendingWrite = writer.write('pending');
    failures[name](writer);
    const failure = await checkFailed(`fromWritable: ${name}`, writer,
                                      pendingWrite);
    await new Promise(setImmediate);
    assert.strictEqual(writable.destroyed, true);
    assert.strictEqual(destroyedWith, failure, name);
  }
}

async function testFromWritableFalsyReasons() {
  for (const reason of [null, 0, '', false]) {
    const writable = new Writable({ write(chunk, encoding, callback) {} });
    writable.on('error', common.mustCall());
    const writer = fromWritable(writable);
    writer.fail(reason);
    await assert.rejects(writer.write('more'), (error) => error === reason);
    await assert.rejects(writer.end(), (error) => error === reason);
  }
}

async function testFileHandle() {
  let i = 0;
  for (const name in failures) {
    const fh = await open(path.join(tmpdir.path, `fail-${i++}.txt`), 'w');
    const writer = fh.writer();
    await writer.write('a');
    failures[name](writer);
    await checkFailed(`filehandle.writer(): ${name}`, writer);
    // The handle is released, and can be written again.
    const writer2 = fh.writer();
    await writer2.end();
    await fh.close();
  }
}

async function testFileHandleFalsyReasons() {
  let i = 0;
  for (const reason of [null, 0, '', false]) {
    const fh = await open(path.join(tmpdir.path, `falsy-${i++}.txt`), 'w');
    const writer = fh.writer();
    writer.fail(reason);
    await assert.rejects(writer.write('more'), (error) => error === reason);
    await assert.rejects(writer.end(), (error) => error === reason);
    await fh.close();
  }
}

(async () => {
  await testFromWritable();
  await testFromWritableFalsyReasons();
  await testFileHandle();
  await testFileHandleFalsyReasons();
})().then(common.mustCall());
