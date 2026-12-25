'use strict';

const common = require('../common');
const assert = require('assert');
const fs = require('fs');

if (process.argv[2] === 'child') {
  const v8 = require('v8');
  const initialLimit = v8.getHeapStatistics().heap_size_limit;

  // Force a GC while the workload is still live, without catching the error.
  process.once('uncaughtExceptionMonitor', common.mustCall((err) => {
    assert.strictEqual(err.code, 'ERR_ACCESS_DENIED');
    global.gc();
    assert(v8.getHeapStatistics().heap_size_limit > initialLimit);
    fs.writeSync(1, err.permission);
  }));

  require('../fixtures/workload/heap-profile-near-heap-limit.js');
  return;
}

if (common.isPi()) {
  common.skip('Too slow for Raspberry Pi devices');
}

const { spawnSyncAndExit } = require('../common/child_process');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();
const allowed = tmpdir.resolve('allowed');
const denied = tmpdir.resolve('denied');
fs.mkdirSync(allowed);
fs.mkdirSync(denied);

spawnSyncAndExit(process.execPath, [
  '--permission',
  '--allow-fs-read=*',
  `--allow-fs-write=${allowed}`,
  '--allow-env=TEST_CWD',
  '--expose-gc',
  '--max-old-space-size=50',
  // Trigger a GC below the automatic heap limit restoration threshold.
  '--max-semi-space-size=4',
  '--single-threaded-gc',
  __filename, 'child',
], {
  cwd: allowed,
  env: { ...process.env, TEST_CWD: denied },
}, {
  status: 1,
  signal: null,
  stdout: 'FileSystemWrite',
  stderr: /ERR_ACCESS_DENIED/,
});
assert.deepStrictEqual(fs.readdirSync(denied), []);
