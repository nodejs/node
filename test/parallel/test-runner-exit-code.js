'use strict';
const common = require('../common');
const fixtures = require('../common/fixtures');
const assert = require('assert');
const { spawnSync, spawn } = require('child_process');
const { once } = require('events');
const { finished } = require('stream/promises');

async function runAndKill(file, expectedTestName) {
  if (common.isWindows) {
    common.printSkipMessage(`signals are not supported in windows, skipping ${file}`);
    return;
  }
  let stdout = '';
  const child = spawn(process.execPath, ['--test', '--test-reporter=tap', file]);
  child.stdout.setEncoding('utf8');
  child.stdout.on('data', (chunk) => {
    if (!stdout.length) child.kill('SIGINT');
    stdout += chunk;
  });
  const [code, signal] = await once(child, 'exit');
  await finished(child.stdout);
  assert(stdout.startsWith('TAP version 13\n'));
  // Verify interrupted test message
  assert(stdout.includes(`Interrupted while running: ${expectedTestName}`),
         `Expected output to contain interrupted test name`);
  assert.strictEqual(signal, null);
  assert.strictEqual(code, 1);
}

if (process.argv[2] === 'child') {
  const test = require('node:test');

  if (process.argv[3] === 'pass') {
    test('passing test', () => {
      assert.strictEqual(true, true);
    });
  } else if (process.argv[3] === 'fail') {
    assert.strictEqual(process.argv[3], 'fail');
    test('failing test', () => {
      assert.strictEqual(true, false);
    });
  } else assert.fail('unreachable');
} else {
  let child = spawnSync(process.execPath, [__filename, 'child', 'pass']);
  assert.strictEqual(child.status, 0);
  assert.strictEqual(child.signal, null);

  child = spawnSync(process.execPath, [
    '--test',
    fixtures.path('test-runner', 'default-behavior', 'subdir', 'subdir_test.js'),
  ]);
  assert.strictEqual(child.status, 0);
  assert.strictEqual(child.signal, null);


  child = spawnSync(process.execPath, [
    '--test',
    fixtures.path('test-runner', 'todo_exit_code.js'),
  ]);
  assert.strictEqual(child.status, 0);
  assert.strictEqual(child.signal, null);
  const stdout = child.stdout.toString();
  assert.match(stdout, /tests 4/);
  assert.match(stdout, /pass 0/);
  assert.match(stdout, /fail 0/);
  assert.match(stdout, /todo 4/);

  child = spawnSync(process.execPath, [__filename, 'child', 'fail']);
  assert.strictEqual(child.status, 1);
  assert.strictEqual(child.signal, null);

  // A failing global after() hook should cause a non-zero exit code.
  child = spawnSync(process.execPath, [
    fixtures.path('test-runner', 'output', 'global_after_should_fail_the_test.js'),
  ]);
  assert.strictEqual(child.status, 1);
  assert.strictEqual(child.signal, null);

  // An error thrown inside describe() should cause a non-zero exit code.
  child = spawnSync(process.execPath, [
    '--test',
    fixtures.path('test-runner', 'describe_error.js'),
  ]);
  assert.strictEqual(child.status, 1);
  assert.strictEqual(child.signal, null);

  // With process isolation (default), the test name shown is the file path
  // because the parent runner only knows about file-level tests
  const neverEndingSync = fixtures.path('test-runner', 'never_ending_sync.js');
  const neverEndingAsync = fixtures.path('test-runner', 'never_ending_async.js');
  runAndKill(neverEndingSync, neverEndingSync).then(common.mustCall());
  runAndKill(neverEndingAsync, neverEndingAsync).then(common.mustCall());
}
