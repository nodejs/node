// Flags: --disable-warning=ExperimentalWarning
'use strict';

// utimes / lutimes accept Date instances, numeric seconds, strings,
// and other values (which fall through to a no-op time value).

const common = require('../common');
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const util = require('util');
const vfs = require('node:vfs');

const myVfs = vfs.create();
myVfs.writeFileSync('/u.txt', 'x');
myVfs.symlinkSync('/u.txt', '/lk');

// Numeric seconds branch
myVfs.utimesSync('/u.txt', 1000, 2000);

// Date object branch
myVfs.utimesSync('/u.txt', new Date(3000000), new Date(4000000));

// String time → DateNow() fallback
myVfs.utimesSync('/u.txt', 'now', 'now');

// null/undefined → fallthrough (returns the value as-is)
myVfs.utimesSync('/u.txt', null, undefined);

// lutimes for symlinks
myVfs.lutimesSync('/lk', new Date(0), new Date(0));

// fs.constants.UTIME_OMIT leaves a time unchanged, and fs.constants.UTIME_NOW
// sets it to the current time.
{
  const { UTIME_NOW, UTIME_OMIT } = fs.constants;

  function assertIsNow(timeMs, start) {
    assert(timeMs >= start && timeMs <= Date.now(), `${timeMs} is not now`);
  }

  function check(file, setter) {
    myVfs.utimesSync(file, 1000, 2000);

    setter(UTIME_OMIT, 3000);
    assert.strictEqual(myVfs.statSync(file).atimeMs, 1000 * 1000);
    assert.strictEqual(myVfs.statSync(file).mtimeMs, 3000 * 1000);

    setter(4000, UTIME_OMIT);
    assert.strictEqual(myVfs.statSync(file).atimeMs, 4000 * 1000);
    assert.strictEqual(myVfs.statSync(file).mtimeMs, 3000 * 1000);

    setter(UTIME_OMIT, UTIME_OMIT);
    assert.strictEqual(myVfs.statSync(file).atimeMs, 4000 * 1000);
    assert.strictEqual(myVfs.statSync(file).mtimeMs, 3000 * 1000);

    let start = Date.now();
    setter(UTIME_OMIT, UTIME_NOW);
    assert.strictEqual(myVfs.statSync(file).atimeMs, 4000 * 1000);
    assertIsNow(myVfs.statSync(file).mtimeMs, start);

    start = Date.now();
    setter(UTIME_NOW, 5000);
    assertIsNow(myVfs.statSync(file).atimeMs, start);
    assert.strictEqual(myVfs.statSync(file).mtimeMs, 5000 * 1000);
  }

  // Called on the VFS.
  check('/u.txt', (atime, mtime) => myVfs.utimesSync('/u.txt', atime, mtime));
  check('/u.txt', (atime, mtime) => myVfs.lutimesSync('/u.txt', atime, mtime));

  // Called through fs.
  const mountPoint = myVfs.mount();
  const target = path.join(mountPoint, 'u.txt');
  check(target, (atime, mtime) => fs.utimesSync(target, atime, mtime));
  check(target, (atime, mtime) => fs.lutimesSync(target, atime, mtime));
  check(target, (atime, mtime) => {
    const fd = fs.openSync(target, 'r+');
    try {
      fs.futimesSync(fd, atime, mtime);
    } finally {
      fs.closeSync(fd);
    }
  });

  (async () => {
    myVfs.utimesSync(target, 1000, 2000);

    await fs.promises.utimes(target, UTIME_OMIT, 3000);
    assert.strictEqual(myVfs.statSync(target).atimeMs, 1000 * 1000);
    assert.strictEqual(myVfs.statSync(target).mtimeMs, 3000 * 1000);

    await fs.promises.lutimes(target, 4000, UTIME_OMIT);
    assert.strictEqual(myVfs.statSync(target).atimeMs, 4000 * 1000);
    assert.strictEqual(myVfs.statSync(target).mtimeMs, 3000 * 1000);

    const handle = await fs.promises.open(target, 'r+');
    let start = Date.now();
    await handle.utimes(UTIME_NOW, UTIME_OMIT);
    await handle.close();
    assertIsNow(myVfs.statSync(target).atimeMs, start);
    assert.strictEqual(myVfs.statSync(target).mtimeMs, 3000 * 1000);

    start = Date.now();
    await util.promisify(fs.utimes)(target, 5000, UTIME_NOW);
    assert.strictEqual(myVfs.statSync(target).atimeMs, 5000 * 1000);
    assertIsNow(myVfs.statSync(target).mtimeMs, start);

    myVfs.unmount();
  })().then(common.mustCall());
}

// Times before the epoch and fractional seconds are reported back unchanged,
// both as Stats and as BigIntStats.
{
  const v = vfs.create();
  v.writeFileSync('/neg.txt', 'x');

  v.utimesSync('/neg.txt', -1.5, -0.5);
  let st = v.statSync('/neg.txt');
  assert.strictEqual(st.atimeMs, -1500);
  assert.strictEqual(st.mtimeMs, -500);
  assert.strictEqual(st.atime.getTime(), -1500);
  assert.strictEqual(st.mtime.getTime(), -500);

  let bigSt = v.statSync('/neg.txt', { bigint: true });
  assert.strictEqual(bigSt.atimeNs, -1_500_000_000n);
  assert.strictEqual(bigSt.mtimeNs, -500_000_000n);

  // 0.1234 * 1000 is 123.39999999999999, which is not a whole number of ns.
  v.utimesSync('/neg.txt', 0.1234, -0.1234);
  st = v.statSync('/neg.txt');
  assert.strictEqual(st.atime.getTime(), 123);
  assert.strictEqual(st.mtime.getTime(), -123);
  bigSt = v.statSync('/neg.txt', { bigint: true });
  assert.strictEqual(bigSt.atimeNs, 123_400_000n);
  assert.strictEqual(bigSt.mtimeNs, -123_400_000n);
}
