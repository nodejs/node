'use strict';
const common = require('../common');
if (common.isWindows)
  common.skip('requires a POSIX shell with ulimit');

const assert = require('node:assert');
const { spawnSync } = require('node:child_process');
const fs = require('node:fs');
const tmpdir = require('../common/tmpdir');

if (process.argv[2] !== 'child') {
  const child = spawnSync('/bin/sh', [
    '-c', 'ulimit -n 128 && exec "$0" "$@"',
    process.execPath, __filename, 'child',
  ], { encoding: 'utf8' });
  assert.strictEqual(child.status, 0, child.stderr);
  return;
}

tmpdir.refresh();
const file = tmpdir.resolve('file');
fs.writeFileSync(file, '');

function timeRemoval(maxRetries, retryDelay) {
  const start = performance.now();
  assert.throws(() => fs.rmSync(tmpdir.path, {
    recursive: true, maxRetries, retryDelay,
  }), { syscall: 'rm' });
  return performance.now() - start;
}

// Exhaust the child's descriptors so opening the directory fails with EMFILE.
const fds = [];
try {
  assert.throws(() => {
    for (let i = 0; i < 128; i++)
      fds.push(fs.openSync(file, 'r'));
  }, { code: 'EMFILE' });

  const elapsed = timeRemoval(3, 100);
  assert.ok(elapsed >= 600, `Expected at least 100 + 200 + 300 ms, got ${elapsed} ms`);

  // A large delay leaves plenty of headroom for a busy test runner.
  const noRetries = timeRemoval(0, 5000);
  assert.ok(noRetries < 2500, `Unexpected wait after the last attempt: ${noRetries} ms`);
} finally {
  for (const fd of fds)
    fs.closeSync(fd);
}
