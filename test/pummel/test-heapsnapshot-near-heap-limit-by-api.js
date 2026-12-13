// Copy from test-heapsnapshot-near-heap-limit.js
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
const v8 = require('v8');

const invalidValues = [-1, '', {}, NaN, undefined];
for (let i = 0; i < invalidValues.length; i++) {
  assert.throws(() => v8.setHeapSnapshotNearHeapLimit(invalidValues[i]),
                /ERR_INVALID_ARG_TYPE|ERR_OUT_OF_RANGE/);
}

// Set twice
v8.setHeapSnapshotNearHeapLimit(1);
v8.setHeapSnapshotNearHeapLimit(2);

const env = {
  ...process.env,
  NODE_DEBUG_NATIVE: 'diagnostics',
};

{
  tmpdir.refresh();
  const allowed = tmpdir.resolve('allowed');
  const denied = tmpdir.resolve('denied');
  fs.mkdirSync(allowed);
  fs.mkdirSync(denied);
  const child = spawnSync(process.execPath, [
    '--permission',
    '--allow-fs-read=*',
    `--allow-fs-write=${allowed}`,
    '--allow-env=limit,TEST_CWD',
    '--max-old-space-size=50',
    // Reach the heap limit inside a GC, where V8 does not allow JavaScript.
    '--single-threaded-gc',
    fixtures.path('workload', 'grow-and-set-near-heap-limit.js'),
  ], {
    cwd: allowed,
    env: {
      ...env,
      limit: 1,
      TEST_CWD: denied,
    },
  });
  const stderr = child.stderr.toString();
  assert.strictEqual(child.status, 1);
  assert.match(stderr, /ERR_ACCESS_DENIED/);
  assert.deepStrictEqual(fs.readdirSync(denied), []);
}

{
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
    '--max-semi-space-size=1',
    fixtures.path('workload', 'grow-and-set-near-heap-limit.js'),
  ], {
    cwd: allowed,
    env: {
      ...env,
      limit: 1,
      TEST_CWD: denied,
    },
  });
  const stderr = child.stderr.toString();
  assert(common.nodeProcessAborted(child.status, child.signal),
         'process should have aborted, but did not');
  assert.doesNotMatch(stderr, /ERR_ACCESS_DENIED/);
  const list = fs.readdirSync(denied)
    .filter((file) => file.endsWith('.heapsnapshot'));
  assert.strictEqual(list.length, 1);
}

{
  console.log('\nTesting set by cmd option and api');
  tmpdir.refresh();
  const child = spawnSync(process.execPath, [
    '--trace-gc',
    '--heapsnapshot-near-heap-limit=1',
    '--max-old-space-size=50',
    fixtures.path('workload', 'grow-and-set-near-heap-limit.js'),
  ], {
    cwd: tmpdir.path,
    env: {
      ...env,
      limit: 2,
    },
  });
  console.log(child.stdout.toString());
  const stderr = child.stderr.toString();
  console.log(stderr);
  assert(common.nodeProcessAborted(child.status, child.signal),
         'process should have aborted, but did not');
  const list = fs.readdirSync(tmpdir.path)
    .filter((file) => file.endsWith('.heapsnapshot'));
  const risky = [...stderr.matchAll(
    /Not generating snapshots because it's too risky/g)].length;
  assert(list.length + risky > 0 && list.length <= 1,
         `Generated ${list.length} snapshots ` +
                     `and ${risky} was too risky`);
}

{
  console.log('\nTesting limit = 1');
  tmpdir.refresh();
  const child = spawnSync(process.execPath, [
    '--trace-gc',
    '--max-old-space-size=50',
    fixtures.path('workload', 'grow-and-set-near-heap-limit.js'),
  ], {
    cwd: tmpdir.path,
    env: {
      ...env,
      limit: 1,
    },
  });
  console.log(child.stdout.toString());
  const stderr = child.stderr.toString();
  console.log(stderr);
  assert(common.nodeProcessAborted(child.status, child.signal),
         'process should have aborted, but did not');
  const list = fs.readdirSync(tmpdir.path)
    .filter((file) => file.endsWith('.heapsnapshot'));
  const risky = [...stderr.matchAll(
    /Not generating snapshots because it's too risky/g)].length;
  assert(list.length + risky > 0 && list.length <= 1,
         `Generated ${list.length} snapshots ` +
                     `and ${risky} was too risky`);
}

{
  console.log('\nTesting set limit twice');
  tmpdir.refresh();
  const child = spawnSync(process.execPath, [
    '--trace-gc',
    '--max-old-space-size=50',
    fixtures.path('workload', 'grow-and-set-near-heap-limit.js'),
  ], {
    cwd: tmpdir.path,
    env: {
      ...env,
      limit: 1,
      limit2: 2,
    },
  });
  console.log(child.stdout.toString());
  const stderr = child.stderr.toString();
  console.log(stderr);
  assert(common.nodeProcessAborted(child.status, child.signal),
         'process should have aborted, but did not');
  const list = fs.readdirSync(tmpdir.path)
    .filter((file) => file.endsWith('.heapsnapshot'));
  const risky = [...stderr.matchAll(
    /Not generating snapshots because it's too risky/g)].length;
  assert(list.length + risky > 0 && list.length <= 1,
         `Generated ${list.length} snapshots ` +
                     `and ${risky} was too risky`);
}

{
  console.log('\nTesting limit = 3');
  tmpdir.refresh();
  const child = spawnSync(process.execPath, [
    '--trace-gc',
    '--max-old-space-size=50',
    fixtures.path('workload', 'grow-and-set-near-heap-limit.js'),
  ], {
    cwd: tmpdir.path,
    env: {
      ...env,
      limit: 3,
    },
  });
  console.log(child.stdout.toString());
  const stderr = child.stderr.toString();
  console.log(stderr);
  assert(common.nodeProcessAborted(child.status, child.signal),
         'process should have aborted, but did not');
  const list = fs.readdirSync(tmpdir.path)
    .filter((file) => file.endsWith('.heapsnapshot'));
  const risky = [...stderr.matchAll(
    /Not generating snapshots because it's too risky/g)].length;
  assert(list.length + risky > 0 && list.length <= 3,
         `Generated ${list.length} snapshots ` +
        `and ${risky} was too risky`);
}
