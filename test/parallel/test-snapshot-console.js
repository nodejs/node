'use strict';

// This tests the console works in the deserialized snapshot.

const common = require('../common');
common.skipIfInspectorDisabled();

const assert = require('assert');
const { spawnSync } = require('child_process');
const tmpdir = require('../common/tmpdir');
const fixtures = require('../common/fixtures');
const fs = require('fs');

tmpdir.refresh();
const blobPath = tmpdir.resolve('snapshot.blob');
const entry = fixtures.path('snapshot', 'console.js');
const expectedTypes = Object.keys(console).map((key) => [key, typeof console[key]]);

{
  const child = spawnSync(process.execPath, [
    '--snapshot-blob',
    blobPath,
    '--build-snapshot',
    entry,
  ], {
    cwd: tmpdir.path
  });
  const stdout = child.stdout.toString();
  if (child.status !== 0) {
    console.log(stdout);
    console.log(child.stderr.toString());
    assert.strictEqual(child.status, 0);
  }
  // console.createTask is unavailable when Node.js builds the snapshot.
  assert.deepStrictEqual(
    JSON.parse(stdout),
    expectedTypes.filter(([key]) => key !== 'createTask'));
  const stats = fs.statSync(tmpdir.resolve('snapshot.blob'));
  assert(stats.isFile());
}

{
  const child = spawnSync(process.execPath, [
    '--snapshot-blob',
    blobPath,
  ], {
    cwd: tmpdir.path,
    env: {
      ...process.env,
    }
  });

  const stdout = child.stdout.toString();
  if (child.status !== 0) {
    console.log(stdout);
    console.log(child.stderr.toString());
    assert.strictEqual(child.status, 0);
  }
  assert.deepStrictEqual(JSON.parse(stdout), expectedTypes);
  assert.strictEqual(child.status, 0);
}
