// Flags: --disable-warning=ExperimentalWarning
'use strict';

const common = require('../common');
const tmpdir = require('../common/tmpdir');
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vfs = require('node:vfs');

const myVfs = vfs.create();
myVfs.mkdirSync('/src/sub', { recursive: true });
myVfs.writeFileSync('/src/a.txt', 'hello');
myVfs.writeFileSync('/src/sub/b.txt', 'world');
const mountPoint = myVfs.mount();
const src = path.join(mountPoint, 'src');

function assertCopied(dest) {
  assert.deepStrictEqual(fs.readdirSync(dest).sort(), ['a.txt', 'sub']);
  assert.strictEqual(fs.readFileSync(path.join(dest, 'a.txt'), 'utf8'), 'hello');
  assert.strictEqual(
    fs.readFileSync(path.join(dest, 'sub/b.txt'), 'utf8'),
    'world',
  );
}

(async () => {
  const promisesDest = path.join(mountPoint, 'dest-promises');
  await fs.promises.cp(src, promisesDest, { recursive: true });
  assertCopied(promisesDest);

  tmpdir.refresh();
  const realSrc = tmpdir.resolve('src');
  fs.mkdirSync(path.join(realSrc, 'sub'), { recursive: true });
  fs.writeFileSync(path.join(realSrc, 'a.txt'), 'hello');
  fs.writeFileSync(path.join(realSrc, 'sub/b.txt'), 'world');
  const realDest = tmpdir.resolve('dest');
  await fs.promises.cp(realSrc, realDest, { recursive: true });
  assertCopied(realDest);

  const callbackDest = path.join(mountPoint, 'dest-callback');
  fs.cp(src, callbackDest, { recursive: true }, common.mustSucceed(() => {
    assertCopied(callbackDest);
    myVfs.unmount();
  }));
})().then(common.mustCall());
