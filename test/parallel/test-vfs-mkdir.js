// Flags: --disable-warning=ExperimentalWarning
'use strict';

// mkdirSync / rmdirSync behaviour: return value, recursive option, mode
// option, error cases.

const common = require('../common');
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vfs = require('node:vfs');

// mkdirSync({ recursive: true }) returns the path of the first newly-
// created directory when some parents already exist.
{
  const myVfs = vfs.create();
  myVfs.mkdirSync('/a');
  const result = myVfs.mkdirSync('/a/b/c', { recursive: true });
  assert.strictEqual(result, '/a/b');
}

// Recursive mkdir follows symlinked intermediate directories, but returns the
// path of the first created directory as requested by the caller.
{
  const myVfs = vfs.create();
  myVfs.mkdirSync('/target');
  myVfs.symlinkSync('/target', '/link');

  const result = myVfs.mkdirSync('/link/subdir/deep', { recursive: true });

  assert.strictEqual(result, '/link/subdir');
  assert.strictEqual(myVfs.existsSync('/target/subdir/deep'), true);
  assert.strictEqual(myVfs.existsSync('/link/subdir/deep'), true);
}

// Recursive mkdir also resolves relative symlink targets from the symlink's
// resolved parent directory.
{
  const myVfs = vfs.create();
  myVfs.mkdirSync('/parent/target', { recursive: true });
  myVfs.symlinkSync('target', '/parent/link');

  myVfs.mkdirSync('/parent/link/subdir', { recursive: true });

  assert.strictEqual(myVfs.existsSync('/parent/target/subdir'), true);
}

// Recursive mkdir through symlinks keeps native error behavior for bad
// intermediate targets.
{
  const myVfs = vfs.create();
  myVfs.symlinkSync('/missing', '/dangling');
  assert.throws(
    () => myVfs.mkdirSync('/dangling/subdir', { recursive: true }),
    { code: 'ENOENT' });
}

{
  const myVfs = vfs.create();
  myVfs.writeFileSync('/file', 'x');
  myVfs.symlinkSync('/file', '/link');
  assert.throws(
    () => myVfs.mkdirSync('/link/subdir', { recursive: true }),
    { code: 'ENOTDIR' });
}

// mkdirSync with explicit mode (non-recursive)
{
  const myVfs = vfs.create();
  myVfs.mkdirSync('/d-mode', { mode: 0o700 });
  assert.strictEqual(myVfs.statSync('/d-mode').mode & 0o777, 0o700);
}

// mkdirSync with explicit mode + recursive
{
  const myVfs = vfs.create();
  myVfs.mkdirSync('/r-mode/sub/deep', { recursive: true, mode: 0o700 });
  assert.strictEqual(myVfs.statSync('/r-mode/sub/deep').mode & 0o777, 0o700);
}

// Recursive mkdir through a regular-file blocker throws ENOTDIR
{
  const myVfs = vfs.create();
  myVfs.writeFileSync('/blocker', 'x');
  assert.throws(
    () => myVfs.mkdirSync('/blocker/sub', { recursive: true }),
    { code: 'ENOTDIR' });
}

// Rmdir on a non-empty directory throws ENOTEMPTY
{
  const myVfs = vfs.create();
  myVfs.mkdirSync('/d');
  myVfs.writeFileSync('/d/x', '');
  assert.throws(() => myVfs.rmdirSync('/d'), { code: 'ENOTEMPTY' });
}

// promises.mkdir uses the same recursive symlink handling.
(async () => {
  const myVfs = vfs.create();
  myVfs.mkdirSync('/target');
  myVfs.symlinkSync('/target', '/link');

  const result = await myVfs.promises.mkdir('/link/subdir/deep',
                                            { recursive: true });

  assert.strictEqual(result, '/link/subdir');
  assert.strictEqual(myVfs.existsSync('/target/subdir/deep'), true);
})().then(common.mustCall());

// Non-recursive mkdir does not follow a final symlink, like mkdir(2). An
// existing link throws EEXIST and is kept, even when its target does not
// resolve.
{
  const links = {
    '/dangling': '/missing',
    '/loop': '/loop',
    '/below-file': '/file/sub',
    '/dir-link': '/dir',
    '/dir-link/nested': '/missing',
  };

  function createVfs() {
    const myVfs = vfs.create();
    myVfs.writeFileSync('/file', 'x');
    myVfs.mkdirSync('/dir');
    for (const [link, target] of Object.entries(links)) {
      myVfs.symlinkSync(target, link);
    }
    return myVfs;
  }

  function assertLinkKept(myVfs, link) {
    assert.strictEqual(myVfs.lstatSync(link).isSymbolicLink(), true);
    assert.strictEqual(myVfs.readlinkSync(link), links[link]);
  }

  for (const link of Object.keys(links)) {
    {
      const myVfs = createVfs();
      assert.throws(() => myVfs.mkdirSync(link), { code: 'EEXIST' });
      assertLinkKept(myVfs, link);
    }

    {
      const myVfs = createVfs();
      assert.rejects(myVfs.promises.mkdir(link), { code: 'EEXIST' })
        .then(common.mustCall(() => {
          assertLinkKept(myVfs, link);
        }));
    }

    {
      const myVfs = createVfs();
      assert.throws(() => fs.mkdirSync(path.join(myVfs.mount(), link)),
                    { code: 'EEXIST' });
      myVfs.unmount();
      assertLinkKept(myVfs, link);
    }

    {
      const myVfs = createVfs();
      fs.mkdir(path.join(myVfs.mount(), link), common.mustCall((err) => {
        assert.strictEqual(err.code, 'EEXIST');
        myVfs.unmount();
        assertLinkKept(myVfs, link);
      }));
    }

    {
      const myVfs = createVfs();
      assert.rejects(fs.promises.mkdir(path.join(myVfs.mount(), link)),
                     { code: 'EEXIST' })
        .then(common.mustCall(() => {
          myVfs.unmount();
          assertLinkKept(myVfs, link);
        }));
    }
  }

  // Recursive mkdir still follows a final symlink, like native fs.
  {
    const myVfs = createVfs();
    assert.strictEqual(myVfs.mkdirSync('/dir-link', { recursive: true }),
                       undefined);
    assert.throws(() => myVfs.mkdirSync('/dangling', { recursive: true }),
                  { code: 'ENOENT' });
    assertLinkKept(myVfs, '/dir-link');
    assertLinkKept(myVfs, '/dangling');
  }

  // A symlink earlier in the path is still followed.
  {
    const myVfs = createVfs();
    myVfs.mkdirSync('/dir-link/new');
    assert.strictEqual(myVfs.statSync('/dir/new').isDirectory(), true);
  }
}
