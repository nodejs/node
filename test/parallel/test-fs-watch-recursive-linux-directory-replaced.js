'use strict';

// This tests the JavaScript recursive fs.watch() implementation (used where
// there is no native one, e.g. Linux): replacing a watched directory with a
// file must not throw from the inotify callback.

const common = require('../common');
if (!common.isLinux)
  common.skip('the recursive watcher is native on this platform');

const assert = require('assert');
const fs = require('fs');
const path = require('path');
const { setTimeout: wait } = require('timers/promises');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();

(async () => {
  const root = tmpdir.resolve('recursive-watch-directory-replaced');
  const directory = path.join(root, 'session', 'state');
  fs.mkdirSync(directory, { recursive: true });

  const watcher = fs.watch(root, { recursive: true });
  watcher.on('error', common.mustNotCall());

  await wait(common.platformTimeout(100));
  fs.rmSync(directory, { recursive: true });
  fs.writeFileSync(directory, 'now a file');
  await wait(common.platformTimeout(100));
  watcher.close();

  assert.strictEqual(fs.statSync(directory).isFile(), true);
})().then(common.mustCall());
