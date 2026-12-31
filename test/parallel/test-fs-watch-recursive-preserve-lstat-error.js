'use strict';

const common = require('../common');

// Recursive watch must preserve errors other than ENOTDIR when looking up a
// previously unknown directory entry.

if (!common.isLinux)
  common.skip('this test exercises Linux directory watch events');

const assert = require('assert');
const fs = require('fs');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();

const file = tmpdir.resolve('file');
const expected = new Error('lstat failed');
expected.code = 'EACCES';

const timeout = setTimeout(() => {
  throw new Error('Timed out waiting for the lstat error');
}, common.platformTimeout(30_000));

const watcher = fs.watch(tmpdir.path, { recursive: true });
watcher.on('change', common.mustNotCall());
watcher.on('error', common.mustNotCall());
watcher.on('close', common.mustCall());

const originalLstatSync = fs.lstatSync;
process.once('uncaughtException', common.mustCall((error) => {
  fs.lstatSync = originalLstatSync;
  clearTimeout(timeout);
  watcher.close();
  assert.strictEqual(error, expected);
}));

fs.lstatSync = common.mustCall((filename) => {
  assert.strictEqual(filename, file);
  throw expected;
});

fs.writeFileSync(file, 'new entry');
