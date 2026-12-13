'use strict';

const common = require('../common');

if (common.isPi()) {
  common.skip('Too slow for Raspberry Pi devices');
}

const tmpdir = require('../common/tmpdir');
const assert = require('assert');
const { spawnSync } = require('child_process');
const fixtures = require('../common/fixtures');
const fs = require('fs');

tmpdir.refresh();
const child = spawnSync(process.execPath, [
  '--max-old-space-size=50',
  fixtures.path('workload', 'heap-profile-near-heap-limit.js'),
], {
  cwd: tmpdir.path,
});

assert(common.nodeProcessAborted(child.status, child.signal),
       'process should have aborted, but did not');

const profiles = fs.readdirSync(tmpdir.path)
  .filter((file) => file.endsWith('.heapprofile'));
assert.strictEqual(profiles.length, 1);

const profile = JSON.parse(
  fs.readFileSync(tmpdir.resolve(profiles[0]), 'utf8'));
assert(profile.head);
assert(profile.samples.length > 0);

{
  // The destination can change after the callback is registered, so the
  // permission must be checked again when the limit is reached.
  tmpdir.refresh();
  const allowed = tmpdir.resolve('allowed');
  const denied = tmpdir.resolve('denied');
  fs.mkdirSync(allowed);
  fs.mkdirSync(denied);
  const child = spawnSync(process.execPath, [
    '--permission',
    '--allow-fs-read=*',
    `--allow-fs-write=${allowed}`,
    '--allow-env=TEST_CWD',
    '--max-old-space-size=50',
    // Reach the heap limit inside a GC, where V8 does not allow JavaScript.
    '--single-threaded-gc',
    fixtures.path('workload', 'heap-profile-near-heap-limit.js'),
  ], {
    cwd: allowed,
    env: {
      ...process.env,
      TEST_CWD: denied,
    },
  });
  assert.strictEqual(child.status, 1);
  assert.match(child.stderr.toString(), /ERR_ACCESS_DENIED/);
  assert.deepStrictEqual(fs.readdirSync(denied), []);
}

{
  // In audit mode the write is not blocked.
  tmpdir.refresh();
  const allowed = tmpdir.resolve('allowed');
  const denied = tmpdir.resolve('denied');
  fs.mkdirSync(allowed);
  fs.mkdirSync(denied);
  const child = spawnSync(process.execPath, [
    '--permission-audit',
    '--allow-fs-read=*',
    `--allow-fs-write=${allowed}`,
    '--max-old-space-size=50',
    fixtures.path('workload', 'heap-profile-near-heap-limit.js'),
  ], {
    cwd: allowed,
    env: {
      ...process.env,
      TEST_CWD: denied,
    },
  });
  assert(common.nodeProcessAborted(child.status, child.signal),
         'process should have aborted, but did not');
  assert.doesNotMatch(child.stderr.toString(), /ERR_ACCESS_DENIED/);
  const profiles = fs.readdirSync(denied)
    .filter((file) => file.endsWith('.heapprofile'));
  assert.strictEqual(profiles.length, 1);
}
