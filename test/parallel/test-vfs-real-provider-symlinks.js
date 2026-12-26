// Flags: --disable-warning=ExperimentalWarning
'use strict';

// Symlink and path-escape behaviour for RealFSProvider.

const common = require('../common');
const tmpdir = require('../common/tmpdir');
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vfs = require('node:vfs');

tmpdir.refresh();
const root = tmpdir.resolve('real-symlinks');
fs.mkdirSync(root, { recursive: true });
const myVfs = vfs.create(new vfs.RealFSProvider(root));

(async () => {
  // .. traversal in VFS paths can't escape root
  {
    const subDir = path.join(root, 'sandbox');
    fs.mkdirSync(subDir, { recursive: true });
    const subVfs = vfs.create(new vfs.RealFSProvider(subDir));
    assert.throws(() => subVfs.statSync('/../hello.txt'), { code: 'ENOENT' });
    assert.throws(() => subVfs.readFileSync('/../../../etc/passwd'),
                  { code: 'ENOENT' });
    fs.rmdirSync(subDir);
  }

  // Path traversal via a non-leading-slash relative path
  {
    const escapeProvider = new vfs.RealFSProvider(root);
    assert.throws(() => escapeProvider.statSync('../etc/passwd'),
                  { code: 'ENOENT' });
  }

  // Symlinks: absolute target rejected with EACCES
  {
    assert.throws(() => myVfs.symlinkSync('/etc/passwd', '/escape'),
                  { code: 'EACCES' });
    await assert.rejects(myVfs.promises.symlink('/etc/passwd', '/escape2'),
                         { code: 'EACCES' });
  }

  // Symlinks: relative target outside root rejected with EACCES
  {
    assert.throws(() => myVfs.symlinkSync('../../escape', '/bad-link'),
                  { code: 'EACCES' });
    await assert.rejects(
      myVfs.promises.symlink('../../escape', '/bad-link2'),
      { code: 'EACCES' });
  }

  // Symlink with relative target inside root — readlink returns target as-is
  {
    fs.writeFileSync(path.join(root, 'rel-target.txt'), 'ok');
    fs.symlinkSync('rel-target.txt', path.join(root, 'rel-link'));
    assert.strictEqual(myVfs.readlinkSync('/rel-link'), 'rel-target.txt');
    assert.strictEqual(await myVfs.promises.readlink('/rel-link'),
                       'rel-target.txt');
  }

  // Symlink whose absolute target is inside root → translated to VFS path
  {
    fs.writeFileSync(path.join(root, 'target.txt'), 'x');
    fs.symlinkSync(path.join(root, 'target.txt'),
                   path.join(root, 'abs-link'));
    assert.strictEqual(myVfs.readlinkSync('/abs-link'), '/target.txt');
    assert.strictEqual(await myVfs.promises.readlink('/abs-link'),
                       '/target.txt');
  }

  // Symlink whose absolute target equals root → '/'
  {
    fs.symlinkSync(root, path.join(root, 'root-link'));
    assert.strictEqual(myVfs.readlinkSync('/root-link'), '/');
    assert.strictEqual(await myVfs.promises.readlink('/root-link'), '/');
  }

  // Symlink that points outside root: realpath rejects with EACCES
  {
    fs.writeFileSync(tmpdir.resolve('outside.txt'), 'forbidden');
    fs.symlinkSync(tmpdir.resolve('outside.txt'),
                   path.join(root, 'esc-link'));

    // Readlink returns the absolute target as-is (no translation since it's
    // outside the root)
    const target = myVfs.readlinkSync('/esc-link');
    assert.strictEqual(target, tmpdir.resolve('outside.txt'));

    // Realpath rejects: the resolved target escapes root
    assert.throws(() => myVfs.realpathSync('/esc-link'), { code: 'EACCES' });
    await assert.rejects(myVfs.promises.realpath('/esc-link'),
                         { code: 'EACCES' });
  }

  // Regression test (sandbox escape via symlink): read/stat/open/write through
  // a symlink whose target is OUTSIDE the root must be rejected, never silently
  // followed. Previously the containment rejection was thrown inside the
  // `try { fs.realpathSync() }` block in RealFSProvider.#resolvePath and, since
  // it carried an ENOENT code, was swallowed by the "path doesn't exist yet"
  // catch -- so the raw (symlink-containing) path was returned and the caller's
  // real fs op followed it out of the root.
  {
    // esc-link (created above) -> <tmpdir>/outside.txt, which contains
    // 'forbidden' and lives outside the provider root.
    assert.throws(() => myVfs.readFileSync('/esc-link'), { code: 'EACCES' });
    assert.throws(() => myVfs.statSync('/esc-link'), { code: 'EACCES' });
    assert.throws(() => myVfs.openSync('/esc-link', 'r'), { code: 'EACCES' });
    await assert.rejects(myVfs.promises.readFile('/esc-link'),
                         { code: 'EACCES' });
    await assert.rejects(myVfs.promises.open('/esc-link', 'r'),
                         { code: 'EACCES' });

    // A write through the symlink must not touch the out-of-root file.
    assert.throws(() => myVfs.writeFileSync('/esc-link', 'pwned'),
                  { code: 'EACCES' });
    assert.strictEqual(
      fs.readFileSync(path.join(tmpdir.path, 'outside.txt'), 'utf8'),
      'forbidden');
  }

  // Regression test: creating a NEW file underneath a directory symlink that
  // points outside the root must be rejected (the ENOENT "create" branch,
  // which relied on #verifyAncestorInRoot -- previously a no-op because it
  // swallowed its own containment rejection).
  {
    const outsideDir = path.join(tmpdir.path, 'outside-dir');
    fs.mkdirSync(outsideDir, { recursive: true });
    fs.symlinkSync(outsideDir, path.join(root, 'esc-dir'));

    assert.throws(() => myVfs.writeFileSync('/esc-dir/pwned.txt', 'x'),
                  { code: 'EACCES' });
    assert.throws(() => myVfs.openSync('/esc-dir/pwned.txt', 'w'),
                  { code: 'EACCES' });
    await assert.rejects(myVfs.promises.writeFile('/esc-dir/pwned.txt', 'x'),
                         { code: 'EACCES' });

    // Nothing must have been created outside the root.
    assert.strictEqual(fs.existsSync(path.join(outsideDir, 'pwned.txt')), false);
  }

  // Removing or renaming a symlink acts on the link, not on its target.
  {
    const dir = path.join(root, 'no-follow');
    const target = path.join(dir, 'target.txt');
    const link = path.join(dir, 'link');
    const moved = path.join(dir, 'moved');
    fs.mkdirSync(path.join(dir, 'sub'), { recursive: true });
    fs.writeFileSync(target, 'keep');

    const assertTargetKept = () => {
      assert.strictEqual(fs.readFileSync(target, 'utf8'), 'keep');
    };
    const assertGone = (p) => {
      assert.throws(() => fs.lstatSync(p), { code: 'ENOENT' });
    };

    for (const remove of [
      (p) => myVfs.unlinkSync(p),
      (p) => myVfs.rmSync(p),
      (p) => myVfs.promises.unlink(p),
      (p) => myVfs.promises.rm(p),
    ]) {
      fs.symlinkSync('target.txt', link);
      await remove('/no-follow/link');
      assertGone(link);
      assertTargetKept();
    }

    // Recursive removal of a directory must not reach through a link in it.
    fs.symlinkSync('../target.txt', path.join(dir, 'sub', 'link'));
    myVfs.rmSync('/no-follow/sub', { recursive: true });
    assertGone(path.join(dir, 'sub'));
    assertTargetKept();

    for (const rename of [
      (from, to) => myVfs.renameSync(from, to),
      (from, to) => myVfs.promises.rename(from, to),
    ]) {
      // Renaming a link moves the link.
      fs.symlinkSync('target.txt', link);
      await rename('/no-follow/link', '/no-follow/moved');
      assertGone(link);
      assert.strictEqual(fs.readlinkSync(moved), 'target.txt');
      assertTargetKept();
      fs.unlinkSync(moved);

      // Renaming onto a link replaces the link.
      fs.symlinkSync('target.txt', link);
      fs.writeFileSync(moved, 'new');
      await rename('/no-follow/moved', '/no-follow/link');
      assert.strictEqual(fs.lstatSync(link).isSymbolicLink(), false);
      assert.strictEqual(fs.readFileSync(link, 'utf8'), 'new');
      assertTargetKept();
      fs.unlinkSync(link);
    }

    // rmdir() on a link to a directory must not remove the directory.
    const empty = path.join(dir, 'empty');
    fs.mkdirSync(empty);
    fs.symlinkSync('empty', link, 'dir');
    if (common.isWindows) {
      // Windows removes a directory link itself.
      myVfs.rmdirSync('/no-follow/link');
      assertGone(link);
      fs.symlinkSync('empty', link, 'dir');
      await myVfs.promises.rmdir('/no-follow/link');
      assertGone(link);
    } else {
      assert.throws(() => myVfs.rmdirSync('/no-follow/link'),
                    { code: 'ENOTDIR' });
      await assert.rejects(myVfs.promises.rmdir('/no-follow/link'),
                           { code: 'ENOTDIR' });
    }
    assert.strictEqual(fs.statSync(empty).isDirectory(), true);
  }

  // Realpath on root and on a subdir
  {
    fs.mkdirSync(path.join(root, 'sub2'), { recursive: true });
    assert.strictEqual(myVfs.realpathSync('/'), '/');
    assert.strictEqual(myVfs.realpathSync('/sub2'), '/sub2');
    assert.strictEqual(await myVfs.promises.realpath('/sub2'), '/sub2');
  }

  // RealFSProvider with a rootPath that already ends in path.sep
  {
    fs.writeFileSync(path.join(root, 'tr.txt'), 'tr');
    const trailingProvider = new vfs.RealFSProvider(root + path.sep);
    assert.strictEqual(trailingProvider.readFileSync('/tr.txt', 'utf8'), 'tr');
  }
})().then(common.mustCall());
