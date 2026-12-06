'use strict';
const common = require('../common');
common.skipIfFFIMissing();
const assert = require('node:assert');
const { test } = require('node:test');
const { spawnSyncAndAssert } = require('../common/child_process');

if (process.argv[2] === 'child') {
  const { dlopen } = require('node:ffi');
  const { fixtureSymbols, libraryPath } = require('./ffi-test-common');
  const { lib, functions } = dlopen(libraryPath, fixtureSymbols);
  process.on('uncaughtException', common.mustNotCall());
  const callback = lib.registerCallback(function throwingCallback() {
    throw new Error('boom');
  });
  functions.call_void_callback(callback);
  return;
}

test('ffi reports the original callback exception and exits', () => {
  spawnSyncAndAssert(process.execPath, [__filename, 'child'], {
    status: 1,
    stderr(output) {
      assert.match(output, /Error: boom/);
      assert.match(output, /at throwingCallback\b/);
    },
  });
});
