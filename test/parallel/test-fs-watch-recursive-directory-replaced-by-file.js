'use strict';

const common = require('../common');

// Replacing a watched directory with a file must not throw, and the recursive
// watcher must continue reporting subsequent changes.

if (!common.isLinux)
  common.skip('this test exercises Linux directory watch events');

const fs = require('fs');
const path = require('path');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();

const root = tmpdir.resolve('root');
const directory = path.join(root, 'session', 'state');
const probe = path.join(root, 'probe');
fs.mkdirSync(directory, { recursive: true });

const timeout = setTimeout(() => {
  throw new Error('Timed out waiting for the watcher to report a subsequent change');
}, common.platformTimeout(30_000));

let closeScheduled = false;
const watcher = fs.watch(root, { recursive: true }, (eventType, filename) => {
  if (filename === 'probe' && !closeScheduled) {
    closeScheduled = true;
    setImmediate(() => {
      clearTimeout(timeout);
      watcher.close();
    });
  }
});
watcher.on('error', common.mustNotCall());
watcher.on('close', common.mustCall());

// Replacing the directory before its queued events run leaves an event for
// the old directory's own basename, beneath what is now a regular file.
fs.rmSync(directory, { recursive: true });
fs.writeFileSync(directory, 'now a file');

setImmediate(() => fs.writeFileSync(probe, 'still watching'));
