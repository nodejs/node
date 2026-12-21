'use strict';
// Source-mapped ranges are not always nested. Merging two processes must still
// produce a coverage report instead of throwing. See nodejs/node#66873.
const common = require('../common');
const assert = require('node:assert');
const { spawnSync } = require('node:child_process');
const { test } = require('node:test');
const fixtures = require('../common/fixtures');
const tmpdir = require('../common/tmpdir');

common.skipIfInspectorDisabled();
tmpdir.refresh();

const fixture = fixtures.path('test-runner', 'coverage-source-map-merge');

test('merging source-mapped coverage from two processes still reports', () => {
  const result = spawnSync(process.execPath, [
    '--enable-source-maps',
    '--experimental-test-coverage',
    '--test',
    // Fixture files live under test/, which is excluded from coverage by default.
    '--test-coverage-exclude=!test/**',
    '--test-reporter',
    'tap',
    'a.test.mjs',
    'b.test.mjs',
  ], {
    cwd: fixture,
    env: { ...process.env, NODE_TEST_TMPDIR: tmpdir.path },
    encoding: 'utf8',
  });

  assert.doesNotMatch(result.stdout + result.stderr, /Could not report code coverage/);
  assert.match(result.stdout, /example\.ts/);
  assert.strictEqual(result.status, 0);
});
