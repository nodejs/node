'use strict';

// This tests that the per-user compile cache directory is only accessible to
// its owner, and is not used if it is owned by another user.

const common = require('../common');
if (common.isWindows) {
  common.skip('the compile cache is not split by user on Windows');
}

const { spawnSyncAndAssert } = require('../common/compile-cache');
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const fixtures = require('../common/fixtures');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();
const script = tmpdir.resolve('empty.js');
fs.copyFileSync(fixtures.path('empty.js'), script);

function run(cacheDir, env = {}) {
  const { stderr } = spawnSyncAndAssert(
    process.execPath,
    [script],
    {
      env: {
        ...process.env,
        NODE_DEBUG_NATIVE: 'COMPILE_CACHE',
        NODE_COMPILE_CACHE: cacheDir,
        NODE_COMPILE_CACHE_PORTABLE: undefined,
        NODE_COMPILE_CACHE_READONLY: undefined,
        ...env,
      },
      cwd: tmpdir.path,
    },
    {});
  return stderr;
}

const created = tmpdir.resolve('created');
assert.match(run(created), /writing cache for .*empty\.js.*success/);
const [tag] = fs.readdirSync(created);
assert.strictEqual(fs.statSync(path.join(created, tag)).mode & 0o777, 0o700);

{
  // A symbolic link of the current user's to the cache directory is followed.
  const base = tmpdir.resolve('link');
  fs.mkdirSync(base);
  fs.symlinkSync(path.join(created, tag), path.join(base, tag), 'dir');
  assert.match(run(base), /cache for .*empty\.js was accepted/);
}

if (process.getuid() === 0) {
  // Only root can create directories owned by another user.
  const otherUid = 12345;

  function assertSkipped(base, reason, env) {
    const stderr = run(base, env);
    const message =
      `Skipping compile cache because ${path.join(base, tag)} ${reason}`;
    assert.ok(stderr.includes(message), stderr);
    assert.doesNotMatch(stderr, /reading cache from|writing cache for/);
  }

  {
    const base = tmpdir.resolve('other-owner');
    fs.cpSync(created, base, { recursive: true });
    fs.chownSync(path.join(base, tag), otherUid, otherUid);
    assertSkipped(base, 'is owned by another user');
    assertSkipped(base, 'is owned by another user',
                  { NODE_COMPILE_CACHE_READONLY: '1' });
  }

  {
    const base = tmpdir.resolve('other-owner-link');
    fs.mkdirSync(base);
    fs.symlinkSync(path.join(created, tag), path.join(base, tag), 'dir');
    fs.lchownSync(path.join(base, tag), otherUid, otherUid);
    assertSkipped(base, 'is a symbolic link owned by another user');
  }

  {
    // A portable cache is shared between users.
    const base = tmpdir.resolve('portable');
    const env = { NODE_COMPILE_CACHE_PORTABLE: '1' };
    run(base, env);
    const [portableTag] = fs.readdirSync(base);
    fs.chownSync(path.join(base, portableTag), otherUid, otherUid);
    assert.match(run(base, env), /cache for .*empty\.js was accepted/);
  }
}
