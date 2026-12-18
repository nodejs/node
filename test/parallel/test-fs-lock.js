'use strict';

// Lock semantics, checked through the sync API.

const common = require('../common');
if (common.isAIX || common.isIBMi) common.skip('flock() is not available');

const assert = require('assert');
const fs = require('fs');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();
const file = tmpdir.resolve('lock');
fs.writeFileSync(file, 'data');

function open() {
  return fs.openSync(file, 'r+');
}

{
  // A lock belongs to the open file. A second open of the same file in the
  // same process conflicts with it.
  const a = open();
  const b = open();
  assert.strictEqual(fs.tryLockSync(a), true);
  assert.strictEqual(fs.tryLockSync(b), false);
  assert.strictEqual(fs.tryLockSync(b, { mode: 'shared' }), false);

  // Opening and closing the file elsewhere doesn't release the lock, unlike
  // fcntl() locks.
  fs.closeSync(open());
  assert.strictEqual(fs.tryLockSync(b), false);

  // Locking again through the same open file succeeds.
  assert.strictEqual(fs.tryLockSync(a), true);
  fs.lockSync(a);

  fs.unlockSync(a);
  assert.strictEqual(fs.tryLockSync(b), true);
  assert.strictEqual(fs.tryLockSync(a), false);

  // Closing the file releases the lock.
  fs.closeSync(b);
  assert.strictEqual(fs.tryLockSync(a), true);
  fs.closeSync(a);
}

{
  // Shared locks don't conflict with each other, only with exclusive ones.
  const a = open();
  const b = open();
  const c = open();
  assert.strictEqual(fs.tryLockSync(a, { mode: 'shared' }), true);
  assert.strictEqual(fs.tryLockSync(b, { mode: 'shared' }), true);
  assert.strictEqual(fs.tryLockSync(c), false);

  // Converting a lock: `a` can't become exclusive while `b` holds a shared
  // lock. Like flock(), a failed conversion may drop the shared lock, so the
  // test doesn't depend on what `a` holds afterwards.
  assert.strictEqual(fs.tryLockSync(a), false);
  fs.unlockSync(a);
  fs.unlockSync(b);
  assert.strictEqual(fs.tryLockSync(c), true);
  for (const fd of [a, b, c]) fs.closeSync(fd);
}

{
  // The lock is advisory: another open file can still read and write.
  const a = open();
  assert.strictEqual(fs.tryLockSync(a), true);
  fs.writeFileSync(file, 'changed');
  assert.strictEqual(fs.readFileSync(file, 'utf8'), 'changed');
  fs.closeSync(a);
}

{
  // Unlocking a file that isn't locked succeeds.
  const a = open();
  fs.unlockSync(a);
  fs.closeSync(a);
}

{
  // A read-only file can take an exclusive lock.
  const a = fs.openSync(file, 'r');
  assert.strictEqual(fs.tryLockSync(a), true);
  fs.closeSync(a);
}

{
  // Argument validation.
  const a = open();
  for (const fn of [fs.lockSync, fs.tryLockSync]) {
    assert.throws(() => fn(a, { mode: 'read' }), { code: 'ERR_INVALID_ARG_VALUE' });
    assert.throws(() => fn(a, 'exclusive'), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => fn('1'), { code: 'ERR_INVALID_ARG_TYPE' });
  }
  assert.throws(() => fs.unlockSync(-1), { code: 'ERR_OUT_OF_RANGE' });
  fs.closeSync(a);

  // `a` is closed now.
  assert.throws(() => fs.tryLockSync(a), { code: 'EBADF', syscall: 'lock' });
  assert.throws(() => fs.lockSync(a), { code: 'EBADF', syscall: 'lock' });
  assert.throws(() => fs.unlockSync(a), { code: 'EBADF', syscall: 'unlock' });
}
