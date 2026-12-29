// Flags: --disable-warning=ExperimentalWarning
'use strict';

const common = require('../common');

if (common.isIBMi)
  common.skip('IBMi does not support `fs.watch()`');

const tmpdir = require('../common/tmpdir');
const assert = require('assert');
const { once } = require('events');
const fs = require('fs');
const path = require('path');
const vfs = require('node:vfs');

tmpdir.refresh();
const realFile = tmpdir.resolve('real.txt');
fs.writeFileSync(realFile, 'a');

const myVfs = vfs.create();
myVfs.writeFileSync('/virtual.txt', 'a');
const virtualFile = path.join(myVfs.mount(), 'virtual.txt');

fs.watch(realFile, 'utf8', () => {}).close();
fs.watch(realFile, 'buffer').close();

const realVfs = vfs.create(new vfs.RealFSProvider(tmpdir.path));
fs.watch(path.join(realVfs.mount(), 'real.txt'), 'utf8', () => {}).close();
realVfs.unmount();

(async () => {
  const watcher = fs.watch(virtualFile, 'buffer');
  const changed = once(watcher, 'change');
  fs.writeFileSync(virtualFile, 'longer-content-changed');
  const [eventType, filename] = await changed;
  assert.strictEqual(eventType, 'change');
  assert.deepStrictEqual(filename, Buffer.from('virtual.txt'));
  watcher.close();
  myVfs.unmount();
})().then(common.mustCall());
