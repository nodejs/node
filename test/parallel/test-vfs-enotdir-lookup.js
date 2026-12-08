// Flags: --disable-warning=ExperimentalWarning
'use strict';

const common = require('../common');
const assert = require('assert');
const vfs = require('node:vfs');

const enotdir = { code: 'ENOTDIR' };

const myVfs = vfs.create();
myVfs.writeFileSync('/file.txt', 'x');
myVfs.symlinkSync('/file.txt', '/link');
myVfs.mkdirSync('/dir');
myVfs.symlinkSync('/file.txt/sub', '/dir/broken');

for (const path of ['/file.txt/sub', '/file.txt/sub/deeper', '/link/sub']) {
  for (const method of [
    'readdirSync', 'statSync', 'lstatSync', 'readFileSync', 'accessSync',
    'readlinkSync', 'realpathSync', 'unlinkSync', 'rmdirSync', 'opendirSync',
  ]) {
    assert.throws(() => myVfs[method](path), enotdir, `${method}(${path})`);
  }
  assert.throws(() => myVfs.mkdirSync(`${path}/x`), enotdir);
  assert.throws(() => myVfs.writeFileSync(`${path}/x`, 'x'), enotdir);
}

assert.throws(() => myVfs.statSync('/dir/broken'), enotdir);
assert.throws(() => myVfs.statSync('/dir/broken/x'), enotdir);
assert.throws(() => myVfs.mkdirSync('/dir/broken/x'), enotdir);
assert.throws(() => myVfs.mkdirSync('/dir/broken/x', { recursive: true }),
              enotdir);
assert.throws(() => myVfs.writeFileSync('/dir/broken/x', 'x'), enotdir);
assert.throws(() => myVfs.rmSync('/file.txt/sub', { force: true }), enotdir);
myVfs.rmSync('/file.txt/sub', { recursive: true, force: true });
myVfs.rm('/file.txt/sub', { recursive: true, force: true },
         common.mustCall((err) => assert.strictEqual(err.code, 'ENOTDIR')));
myVfs.rm('/file.txt/sub', { force: true },
         common.mustCall((err) => assert.strictEqual(err.code, 'ENOTDIR')));
assert.throws(() => myVfs.statSync('/missing/sub'), { code: 'ENOENT' });
assert.strictEqual(myVfs.existsSync('/file.txt/sub'), false);

(async () => {
  for (const method of [
    'readdir', 'stat', 'lstat', 'readFile', 'access',
    'readlink', 'realpath', 'unlink', 'rmdir',
  ]) {
    await assert.rejects(myVfs.promises[method]('/file.txt/sub'), enotdir,
                         method);
  }
  await assert.rejects(myVfs.promises.rm('/file.txt/sub', { force: true }),
                       enotdir);
  await assert.rejects(
    myVfs.promises.rm('/file.txt/sub', { recursive: true, force: true }),
    enotdir);
})().then(common.mustCall());

{
  const fs = require('fs');
  const mounted = vfs.create();
  mounted.writeFileSync('/file.txt', 'x');
  const prefix = mounted.mount();
  fs.promises.stat(`${prefix}/file.txt/sub`, { throwIfNoEntry: false })
    .then(common.mustCall((stats) => {
      assert.strictEqual(stats, undefined);
      mounted.unmount();
    }));
}
