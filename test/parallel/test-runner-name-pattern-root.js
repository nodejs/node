'use strict';

require('../common');
const tmpdir = require('../common/tmpdir');
const assert = require('node:assert');
const { spawnSync } = require('node:child_process');
const fs = require('node:fs');
const path = require('node:path');

tmpdir.refresh();

const testFile = path.join(tmpdir.path, 'sample.test.js');
fs.writeFileSync(testFile, `
const { test } = require('node:test');
test('fast add', () => console.log('RAN fast add'));
test('slow sync', () => console.log('RAN slow sync'));
test('admin login', () => console.log('RAN admin login'));
test('suite', async (t) => {
  await t.test('nested leaf', () => console.log('RAN nested leaf'));
});
`);

function runWithFlag(flag) {
  const result = spawnSync(process.execPath, [flag, testFile], {
    encoding: 'utf8',
  });
  assert.strictEqual(result.status, 0, result.stderr);
  return result.stdout.split('\n').filter((line) => line.startsWith('RAN '));
}

// Patterns matching '<root>' must not select or skip unrelated user tests.
assert.deepStrictEqual(runWithFlag('--test-name-pattern=root'), []);
assert.deepStrictEqual(runWithFlag('--test-name-pattern=^(?!slow)'), [
  'RAN fast add',
  'RAN admin login',
  'RAN nested leaf',
]);
assert.deepStrictEqual(runWithFlag('--test-skip-pattern=o'), [
  'RAN fast add',
  'RAN nested leaf',
]);

// Matching by direct test name or ancestor suite name still works.
assert.deepStrictEqual(runWithFlag('--test-name-pattern=fast'), [
  'RAN fast add',
]);
assert.deepStrictEqual(runWithFlag('--test-name-pattern=suite'), [
  'RAN nested leaf',
]);
