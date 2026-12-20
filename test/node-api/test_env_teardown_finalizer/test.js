'use strict';
// Regression test for https://github.com/nodejs/node/issues/68402.
// A finalizer enqueued by a garbage collection during the environment
// teardown must not make the napi_env be used after it has been deleted.
// The use-after-free is only detectable with a memory checker, e.g. ASan.

const common = require('../../common');
const assert = require('assert');
const child_process = require('child_process');

if (process.argv[2] === 'child') {
  require(`./build/${common.buildType}/binding`);
} else {
  const { stdout, stderr, status, signal } =
    child_process.spawnSync(process.execPath, [__filename, 'child']);
  assert.strictEqual(
    status, 0,
    `process exited with status(${status}) and signal(${signal}): ${stderr}`);
  assert.deepStrictEqual(stdout.toString().trim().split(/\r?\n/), [
    'cleanup hook',
    'wrap finalizer',
    'instance data finalizer',
  ]);
}
