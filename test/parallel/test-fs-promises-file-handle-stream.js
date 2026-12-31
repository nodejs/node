// Flags: --expose-internals
'use strict';

const common = require('../common');

// The following tests validate base functionality for the fs.promises
// FileHandle.write method.

const fs = require('fs');
const { open } = fs.promises;
const path = require('path');
const tmpdir = require('../common/tmpdir');
const assert = require('assert');
const { getAbortAlgorithmCount } = require('internal/abort_controller');
const { finished } = require('stream/promises');
const { buffer } = require('stream/consumers');
const tmpDir = tmpdir.path;

tmpdir.refresh();

async function validateWrite() {
  const filePathForHandle = path.resolve(tmpDir, 'tmp-write.txt');
  const fileHandle = await open(filePathForHandle, 'w');
  const buffer = Buffer.from('Hello world'.repeat(100), 'utf8');

  const stream = fileHandle.createWriteStream();
  stream.end(buffer);
  await finished(stream);

  const readFileData = fs.readFileSync(filePathForHandle);
  assert.deepStrictEqual(buffer, readFileData);
}

async function validateRead() {
  const filePathForHandle = path.resolve(tmpDir, 'tmp-read.txt');
  const buf = Buffer.from('Hello world'.repeat(100), 'utf8');

  fs.writeFileSync(filePathForHandle, buf);

  const fileHandle = await open(filePathForHandle);
  assert.deepStrictEqual(
    await buffer(fileHandle.createReadStream()),
    buf
  );
}

async function validateFailedStreamConstruction() {
  const filePath = path.resolve(tmpDir, 'tmp-constructor.txt');
  const cases = [
    ['createReadStream', { end: -1 }, 'ERR_OUT_OF_RANGE'],
    ['createReadStream', { highWaterMark: -1 }, 'ERR_INVALID_ARG_VALUE'],
    ['createWriteStream', { start: -1 }, 'ERR_OUT_OF_RANGE'],
    ['createWriteStream', { highWaterMark: -1 }, 'ERR_INVALID_ARG_VALUE'],
  ];

  for (const [method, options, code] of cases) {
    const fileHandle = await open(filePath, 'w+');
    const closeListeners = fileHandle.listenerCount('close');
    assert.throws(() => fileHandle[method](options), { code });
    await fileHandle.stat();
    assert.strictEqual(fileHandle.listenerCount('close'), closeListeners);
    await fileHandle.close();
  }
}

async function validateFailedWriteStreamWithSignal() {
  const filePath = path.resolve(tmpDir, 'tmp-constructor-signal.txt');
  const fileHandle = await open(filePath, 'w+');
  const controller = new AbortController();

  assert.throws(() => fileHandle.createWriteStream({
    encoding: 'buffer',
    signal: controller.signal,
  }), { code: 'ERR_UNKNOWN_ENCODING' });
  await fileHandle.stat();
  assert.strictEqual(fileHandle.listenerCount('close'), 0);
  assert.strictEqual(getAbortAlgorithmCount(controller.signal), 0);
  await fileHandle.close();
}

Promise.all([
  validateWrite(),
  validateRead(),
  validateFailedStreamConstruction(),
  validateFailedWriteStreamWithSignal(),
]).then(common.mustCall());
