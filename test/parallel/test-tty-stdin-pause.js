'use strict';

const common = require('../common');
const assert = require('assert');

if (!common.isWindows || !process.stdin.isTTY)
  common.skip('requires a Windows console');

const { stdin } = process;
stdin.setRawMode(true);
stdin.once('resume', common.mustCall(() => {
  assert.strictEqual(stdin._handle.reading, true);
  stdin.setRawMode(false);
  stdin.pause();
  // A child can inherit stdin synchronously, before the next tick.
  assert.strictEqual(stdin._handle.reading, false);
}));
stdin.resume();
