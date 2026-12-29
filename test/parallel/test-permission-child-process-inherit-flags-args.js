// Flags: --permission --allow-child-process --allow-fs-read=*
// Tests that '--permission' only suppresses Permission Model flag propagation
// when it is passed as a Node.js option of the child process.
'use strict';

const common = require('../common');
const { isMainThread } = require('worker_threads');

if (!isMainThread) {
  common.skip('This test only works on a main thread');
}
if (process.config.variables.node_without_node_options) {
  common.skip('missing NODE_OPTIONS support');
}

const assert = require('assert');
const childProcess = require('child_process');

const source = 'console.log(process.permission?.has("child") ?? "none")';

if (process.argv[2] === 'child') {
  console.log(process.permission?.has('child') ?? 'none');
  return;
}

function run(args, options = {}) {
  const { status, stdout, stderr } = childProcess.spawnSync(
    process.execPath, args, { encoding: 'utf8', ...options });
  assert.strictEqual(status, 0, stderr);
  return stdout.trim();
}

for (const flag of ['--permission', '--permission-audit']) {
  // Script arguments and argv0 do not suppress propagation.
  assert.strictEqual(run([__filename, 'child', flag]), 'true');
  assert.strictEqual(run(['--', __filename, 'child', flag]), 'true');
  assert.strictEqual(run(['-e', source, '--', flag]), 'true');
  assert.strictEqual(run(['--title', 'foo', __filename, 'child', flag]), 'true');
  assert.strictEqual(run(['-e', source], { argv0: flag }), 'true');
}

// A Node.js option before the entry point still suppresses propagation.
assert.strictEqual(run(['--permission', '-e', source]), 'false');
assert.strictEqual(
  run(['--title', 'foo', '-r', 'fs', '--permission', '-e', source]), 'false');
assert.strictEqual(
  run(['-e', source, '--permission', '--', '--permission']), 'false');
assert.strictEqual(
  run(['--permission', '-e', source, '--', '--permission-audit']), 'false');
assert.strictEqual(run(['--permission-audit', '-e', source]), 'false');
assert.strictEqual(
  run(['--title', 'foo', '--permission-audit', __filename, 'child']), 'false');

// fork() passes its arguments to the script, so '--permission' among them
// does not suppress propagation.
function forkChild(args) {
  return new Promise((resolve, reject) => {
    let stdout = '';
    const child = childProcess.fork(__filename, args, { silent: true });
    child.stdout.setEncoding('utf8');
    child.stdout.on('data', (chunk) => { stdout += chunk; });
    child.on('error', reject);
    child.on('exit', (code, signal) => {
      if (code !== 0) {
        reject(new Error('fork exited with ' + code + ' ' + signal));
        return;
      }
      resolve(stdout.trim());
    });
  });
}

(async () => {
  assert.strictEqual(await forkChild(['child', '--permission']), 'true');
  assert.strictEqual(await forkChild(['child', '--permission-audit']), 'true');
  assert.strictEqual(await forkChild(['child']), 'true');
})().then(common.mustCall());
