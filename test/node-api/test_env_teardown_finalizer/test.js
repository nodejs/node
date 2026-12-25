'use strict';
// Regression test for https://github.com/nodejs/node/issues/68402.
// A finalizer enqueued by a garbage collection during the environment
// teardown must not make the napi_env be used after it has been deleted.
// The use-after-free is only detectable with a memory checker, e.g. ASan.

const common = require('../../common');

if (process.argv[2] === 'child') {
  require(`./build/${common.buildType}/binding`);
  return;
}

const assert = require('assert');
const { spawnSyncAndAssert } = require('../../common/child_process');

spawnSyncAndAssert(process.execPath, [__filename, 'child'], {
  trim: true,
  stdout(output) {
    assert.deepStrictEqual(output.split(/\r?\n/), [
      'cleanup hook',
      'wrap finalizer',
      'instance data finalizer',
    ]);
  },
});
