'use strict';

// Refs: https://github.com/nodejs/node/issues/53111
// A change made right after `fs.watch()` returns should be reported.

const common = require('../common');

if (!common.isMacOS)
  common.skip('the issue is specific to macOS');

const assert = require('assert');
const fs = require('fs');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();
const file = tmpdir.resolve('test.json');
fs.writeFileSync(file, '{ }');

let events = 0;
const watcher = fs.watch(file, () => events++);
fs.writeFileSync(file, '{ "test": "test", "test2": "test2" }');

setTimeout(common.mustCall(() => {
  watcher.close();
  assert.notStrictEqual(events, 0);
}), common.platformTimeout(1000));
