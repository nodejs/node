'use strict';

const common = require('../common');
const assert = require('assert');

if (process.argv[2] !== 'child') {
  if (common.isPi()) {
    common.skip('Too slow for Raspberry Pi devices');
  }

  const { spawnSyncAndExitWithoutError } = require('../common/child_process');
  const tmpdir = require('../common/tmpdir');
  const fs = require('fs');

  tmpdir.refresh();
  const allowed = tmpdir.resolve('allowed');
  const denied = tmpdir.resolve('denied');
  fs.mkdirSync(allowed);
  fs.mkdirSync(denied);

  spawnSyncAndExitWithoutError(process.execPath, [
    '--permission',
    '--allow-fs-read=*',
    `--allow-fs-write=${allowed}`,
    '--expose-gc',
    '--max-old-space-size=50',
    // Trigger a GC below the automatic heap limit restoration threshold.
    '--max-semi-space-size=4',
    '--single-threaded-gc',
    __filename, 'child', denied,
  ], { cwd: allowed });
  assert.deepStrictEqual(fs.readdirSync(denied), []);
  return;
}

const v8 = require('v8');
const initialLimit = v8.getHeapStatistics().heap_size_limit;
const profile = v8.startHeapProfile();
v8.setHeapProfileNearHeapLimit(1);
process.chdir(process.argv[3]);

const allocations = [];
function grow() {
  // Keep the allocation size independent of the build configuration.
  allocations.push(new Array(8192).fill(1));
  pending = setImmediate(grow);
}
let pending = setImmediate(grow);

// The heap must stay expanded until the deferred exception is delivered.
process.once('uncaughtException', common.mustCall((err) => {
  assert.strictEqual(err.code, 'ERR_ACCESS_DENIED');
  assert.strictEqual(err.permission, 'FileSystemWrite');
  clearImmediate(pending);
  allocations.length = 0;
  setImmediate(common.mustCall(() => {
    global.gc();
    assert.strictEqual(v8.getHeapStatistics().heap_size_limit, initialLimit);
    profile.stop();
  }));
}));
