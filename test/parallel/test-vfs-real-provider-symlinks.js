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

  // Regression test: chained relative symlink escaping root via an existing
  // in-root symlink (lexical path.resolve() misses symlink expansion).
  {
    const chainRoot = path.join(root, 'chain');
    fs.mkdirSync(path.join(chainRoot, 'a/b'), { recursive: true });
    const chainVfs = vfs.create(new vfs.RealFSProvider(chainRoot));

    // Legitimate in-root symlink pointing to chainRoot itself.
    chainVfs.symlinkSync('../..', '/a/b/rootlink');

    // Escapes chainRoot to <root>/escaped.txt once rootlink is expanded,
    // even though path.resolve(chainRoot, 'a/b/rootlink/../escaped.txt')
    // lexically stays inside chainRoot/a/b.
    const escTarget = 'a/b/rootlink/../escaped.txt';
    assert.throws(() => chainVfs.symlinkSync(escTarget, '/esc-chain'),
                  { code: 'EACCES' });
    await assert.rejects(chainVfs.promises.symlink(escTarget, '/esc-chain2'),
                         { code: 'EACCES' });
    assert.strictEqual(fs.existsSync(path.join(chainRoot, 'esc-chain')), false);
    assert.strictEqual(
      fs.existsSync(path.join(chainRoot, 'esc-chain2')), false);

    // Pre-existing dangling symlink pointing outside chainRoot: open/write/copy
    // must reject with EACCES and must not create any file outside chainRoot.
    const outsideNew = path.join(root, 'dangling-outside.txt');
    fs.symlinkSync(escTarget, path.join(chainRoot, 'dangling-esc'));
    assert.throws(() => chainVfs.openSync('/dangling-esc', 'w'),
                  { code: 'EACCES' });
    assert.throws(() => chainVfs.writeFileSync('/dangling-esc', 'pwned'),
                  { code: 'EACCES' });
    await assert.rejects(chainVfs.promises.open('/dangling-esc', 'w'),
                         { code: 'EACCES' });
    await assert.rejects(chainVfs.promises.writeFile('/dangling-esc', 'pwned'),
                         { code: 'EACCES' });
    fs.writeFileSync(path.join(chainRoot, 'src.txt'), 'data');
    assert.throws(() => chainVfs.copyFileSync('/src.txt', '/dangling-esc'),
                  { code: 'EACCES' });
    await assert.rejects(
      chainVfs.promises.copyFile('/src.txt', '/dangling-esc'),
      { code: 'EACCES' });
    assert.strictEqual(fs.existsSync(outsideNew), false);

    // lstat/readlink on the dangling symlink itself still works (no follow).
    assert.strictEqual(chainVfs.lstatSync('/dangling-esc').isSymbolicLink(),
                       true);
    assert.strictEqual(chainVfs.readlinkSync('/dangling-esc'), escTarget);

    // Creating a file beneath a dangling directory symlink pointing outside
    // chainRoot must also reject with EACCES.
    fs.symlinkSync('a/b/rootlink/../dangling-outside-dir',
                   path.join(chainRoot, 'dangling-esc-dir'));
    assert.throws(() => chainVfs.openSync('/dangling-esc-dir/pwned.txt', 'w'),
                  { code: 'EACCES' });
    assert.throws(() => chainVfs.lstatSync('/dangling-esc-dir/pwned.txt'),
                  { code: 'EACCES' });
    assert.strictEqual(
      fs.existsSync(path.join(root, 'dangling-outside-dir')), false);

    // Sibling-prefix directory name must not bypass containment.
    const siblingName = path.basename(chainRoot) + '-sibling';
    const siblingTarget = `a/b/rootlink/../${siblingName}/pwn.txt`;
    assert.throws(() => chainVfs.symlinkSync(siblingTarget, '/esc-sibling'),
                  { code: 'EACCES' });

    // Stepping outside chainRoot and back in must also be rejected.
    const bounceTarget =
      `a/b/rootlink/../${path.basename(chainRoot)}/src.txt`;
    assert.throws(() => chainVfs.symlinkSync(bounceTarget, '/esc-bounce'),
                  { code: 'EACCES' });

    // Symlink loop must fail with ELOOP rather than infinite recursion.
    fs.symlinkSync('loop', path.join(chainRoot, 'loop'));
    assert.throws(() => chainVfs.symlinkSync('loop/x', '/esc-loop'),
                  { code: 'ELOOP' });

    // Legitimate in-root dangling symlink target remains allowed.
    chainVfs.symlinkSync('a/b/rootlink/a/b/inside-new.txt', '/ok-in-root');
    const fh = chainVfs.openSync('/ok-in-root', 'w');
    fh.writeFileSync('safe');
    fh.closeSync();
    assert.strictEqual(
      fs.readFileSync(path.join(chainRoot, 'a/b/inside-new.txt'), 'utf8'),
      'safe');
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
