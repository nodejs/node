'use strict';
// Regression test for https://github.com/nodejs/node/issues/68092
require('../common');
const fixtures = require('../common/fixtures');
const assert = require('node:assert');
const { spawnSync } = require('node:child_process');
const { test } = require('node:test');

const fixture = fixtures.path('test-runner', 'filtered-async-before-hook.mjs');

for (const args of [
  ['--test-name-pattern=does not match', fixture],
  ['--test', '--test-name-pattern=does not match', fixture],
  ['--test-name-pattern=filters out', fixture],
]) {
  test(`root after() waits for an async before() with ${args.join(' ')}`, () => {
    const child = spawnSync(process.execPath, args);

    assert.strictEqual(child.status, 0, child.stderr.toString());
    assert.match(child.stdout.toString(), /before finished: true/);
  });
}
