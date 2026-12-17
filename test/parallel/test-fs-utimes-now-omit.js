'use strict';

// Tests fs.constants.UTIME_NOW and fs.constants.UTIME_OMIT with fs.utimes(),
// fs.futimes(), fs.lutimes(), and their synchronous and promise-based
// equivalents.

const common = require('../common');
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const { promisify } = require('util');

const tmpdir = require('../common/tmpdir');
tmpdir.refresh();

const { UTIME_NOW, UTIME_OMIT } = fs.constants;

assert.strictEqual(typeof UTIME_NOW, 'symbol');
assert.strictEqual(typeof UTIME_OMIT, 'symbol');
assert.notStrictEqual(UTIME_NOW, UTIME_OMIT);
assert.strictEqual(fs.promises.constants.UTIME_NOW, UTIME_NOW);
assert.strictEqual(fs.promises.constants.UTIME_OMIT, UTIME_OMIT);

function withFd(file, fn) {
  const fd = fs.openSync(file, 'r+');
  try {
    return fn(fd);
  } finally {
    fs.closeSync(fd);
  }
}

// Every way of setting the timestamps of a file.
const setters = [
  ['utimes', promisify(fs.utimes)],
  ['utimesSync', fs.utimesSync],
  ['lutimes', promisify(fs.lutimes)],
  ['lutimesSync', fs.lutimesSync],
  ['futimes', (file, atime, mtime) => {
    const fd = fs.openSync(file, 'r+');
    return promisify(fs.futimes)(fd, atime, mtime)
      .finally(() => fs.closeSync(fd));
  }],
  ['futimesSync', (file, atime, mtime) => {
    withFd(file, (fd) => fs.futimesSync(fd, atime, mtime));
  }],
  ['promises.utimes', fs.promises.utimes],
  ['promises.lutimes', fs.promises.lutimes],
  ['filehandle.utimes', async (file, atime, mtime) => {
    const handle = await fs.promises.open(file, 'r+');
    try {
      await handle.utimes(atime, mtime);
    } finally {
      await handle.close();
    }
  }],
];

function stat(file) {
  // Ensure that the timestamps have been written to disk.
  withFd(file, (fd) => fs.fsyncSync(fd));
  return fs.statSync(file, { bigint: true });
}

// The clock used for file timestamps can be slightly behind Date.now() and
// file systems can round the timestamps.
function isNow(actualMs, start) {
  actualMs = Number(actualMs);
  return actualMs > start - 60_000 && actualMs < Date.now() + 60_000;
}

function assertIsNow(actualMs, start, name) {
  assert(isNow(actualMs, start),
         `${name}: expected ${actualMs} to be close to ${start}`);
}

// Sub-second precision is OS and file system dependent.
function assertCloseTo(actualMs, expectedMs, name) {
  assert(Math.abs(Number(actualMs) - expectedMs) < 2000,
         `${name}: expected ${actualMs} to be close to ${expectedMs}`);
}

// The access time is also updated when another process, such as a file
// indexer, reads the file while the test is running.
function assertAtimeCloseTo(stats, expectedMs, start, name) {
  if (!isNow(stats.atimeMs, start)) {
    assertCloseTo(stats.atimeMs, expectedMs, name);
  }
}

function assertAtimeUnchanged(stats, before, start, name) {
  if (!isNow(stats.atimeMs, start)) {
    assert.strictEqual(stats.atimeNs, before.atimeNs, name);
  }
}

async function test(name, setter) {
  const start = Date.now();
  const file = path.join(tmpdir.path, `${name}.txt`);
  fs.writeFileSync(file, 'test');
  fs.utimesSync(file, 1000.123456, 2000.123456);
  let before = stat(file);

  // Only set the mtime.
  await setter(file, UTIME_OMIT, 3000);
  let after = stat(file);
  assertAtimeUnchanged(after, before, start, name);
  assertCloseTo(after.mtimeMs, 3000 * 1000, name);

  // Only set the atime.
  before = after;
  await setter(file, 4000, UTIME_OMIT);
  after = stat(file);
  assertAtimeCloseTo(after, 4000 * 1000, start, name);
  assert.strictEqual(after.mtimeNs, before.mtimeNs, name);

  // Set neither.
  before = after;
  await setter(file, UTIME_OMIT, UTIME_OMIT);
  after = stat(file);
  assertAtimeUnchanged(after, before, start, name);
  assert.strictEqual(after.mtimeNs, before.mtimeNs, name);

  // Set the mtime to the current time.
  before = after;
  await setter(file, UTIME_OMIT, UTIME_NOW);
  after = stat(file);
  assertAtimeUnchanged(after, before, start, name);
  assertIsNow(after.mtimeMs, start, name);

  // Set the atime to the current time.
  await setter(file, 5000, 6000);
  await setter(file, UTIME_NOW, 7000);
  after = stat(file);
  assertIsNow(after.atimeMs, start, name);
  assertCloseTo(after.mtimeMs, 7000 * 1000, name);

  // Set both to the current time.
  await setter(file, 5000, 6000);
  await setter(file, UTIME_NOW, UTIME_NOW);
  after = stat(file);
  assertIsNow(after.atimeMs, start, name);
  assertIsNow(after.mtimeMs, start, name);
}

(async () => {
  for (const [name, setter] of setters) {
    await test(name, setter);
  }
})().then(common.mustCall());

// The values that the constants are converted to internally are not valid
// times.
{
  const file = path.join(tmpdir.path, 'invalid.txt');
  fs.writeFileSync(file, 'test');
  const expected = { code: 'ERR_INVALID_ARG_TYPE', name: 'TypeError' };
  const invalid = [
    NaN, Infinity, -Infinity, 'NaN', Symbol('UTIME_NOW'), undefined, null,
  ];
  for (const time of invalid) {
    for (const [atime, mtime] of [[time, 1000], [1000, time]]) {
      assert.throws(() => fs.utimesSync(file, atime, mtime), expected);
      assert.throws(() => fs.lutimesSync(file, atime, mtime), expected);
      assert.throws(
        () => fs.utimes(file, atime, mtime, common.mustNotCall()), expected);
      assert.throws(
        () => fs.lutimes(file, atime, mtime, common.mustNotCall()), expected);
      const fd = fs.openSync(file, 'r+');
      assert.throws(() => fs.futimesSync(fd, atime, mtime), expected);
      assert.throws(
        () => fs.futimes(fd, atime, mtime, common.mustNotCall()), expected);
      fs.closeSync(fd);
      assert.rejects(fs.promises.utimes(file, atime, mtime), expected)
        .then(common.mustCall());
      assert.rejects(fs.promises.lutimes(file, atime, mtime), expected)
        .then(common.mustCall());
    }
  }
}
