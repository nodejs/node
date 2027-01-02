// Flags: --disable-warning=ExperimentalWarning
'use strict';

// Advisory file locks are not supported on virtual files, and fail with
// ENOTSUP. Real files still lock while a VFS is mounted.

const common = require('../common');
if (common.isAIX || common.isIBMi) common.skip('flock() is not available');

const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vfs = require('node:vfs');
const tmpdir = require('../common/tmpdir');

const myVfs = vfs.create();
myVfs.writeFileSync('/lock', '');
const mountPoint = myVfs.mount();
const file = path.join(mountPoint, 'lock');
const enotsup = (syscall) => ({ code: 'ENOTSUP', syscall });

// Calls a callback API and rejects with the error it passes.
function callback(fn, ...args) {
  return new Promise((resolve, reject) => {
    fn(...args, common.mustCall((err) => (err ? reject(err) : resolve())));
  });
}

(async () => {
  const fd = fs.openSync(file, 'r+');
  assert.throws(() => fs.lockSync(fd), enotsup('lock'));
  assert.throws(() => fs.tryLockSync(fd, { mode: 'shared' }), enotsup('lock'));
  assert.throws(() => fs.unlockSync(fd), enotsup('unlock'));
  assert.throws(() => fs.lockSync(fd, { mode: 'read' }),
                { code: 'ERR_INVALID_ARG_VALUE' });
  await assert.rejects(callback(fs.lock, fd), enotsup('lock'));
  await assert.rejects(callback(fs.tryLock, fd), enotsup('lock'));
  await assert.rejects(callback(fs.unlock, fd), enotsup('unlock'));
  fs.closeSync(fd);

  const handle = await fs.promises.open(file, 'r+');
  await assert.rejects(handle.lock(), enotsup('lock'));
  await assert.rejects(handle.tryLock(), enotsup('lock'));
  await assert.rejects(handle.unlock(), enotsup('unlock'));
  await handle.close();
  await assert.rejects(handle.lock(), { code: 'EBADF' });

  tmpdir.refresh();
  const real = tmpdir.resolve('lock');
  fs.writeFileSync(real, '');
  const a = fs.openSync(real, 'r+');
  const b = fs.openSync(real, 'r+');
  fs.lockSync(a);
  assert.strictEqual(fs.tryLockSync(b), false);
  fs.closeSync(a);
  fs.closeSync(b);

  myVfs.unmount();
})().then(common.mustCall());
