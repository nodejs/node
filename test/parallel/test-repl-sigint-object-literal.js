'use strict';
const common = require('../common');
if (common.isWindows) {
  // No way to send CTRL_C_EVENT to processes from JS right now.
  common.skip('platform not supported');
}

common.skipIfInspectorDisabled();

const { isMainThread } = require('worker_threads');

if (!isMainThread) {
  common.skip('No signal handling available in Workers');
}

// Input that looks like an object literal, but that is complete and runs
// code, can still be interrupted with SIGINT.

const assert = require('assert');
const { spawn } = require('child_process');

process.env.REPL_TEST_PPID = process.pid;
const child = spawn(process.execPath, ['-i'], {
  stdio: [null, null, 2],
});

let stdout = '';
child.stdout.setEncoding('utf8');
child.stdout.on('data', (c) => {
  stdout += c;
});

child.stdout.once('data', common.mustCall(() => {
  process.on('SIGUSR2', common.mustCall(() => {
    process.kill(child.pid, 'SIGINT');
    child.stdout.once('data', common.mustCall(() => {
      child.stdin.end('6 * 7\n');
    }));
  }));

  child.stdin.write('{ a: (process.kill(+process.env.REPL_TEST_PPID, ' +
                    '"SIGUSR2"), (() => { while (true); })()) }\n');
}));

child.on('close', common.mustCall((code) => {
  assert.strictEqual(code, 0);
  const expected = 'Script execution was interrupted by `SIGINT`';
  assert.ok(
    stdout.includes(expected),
    `Expected stdout to contain "${expected}", got ${stdout}`,
  );
  assert.ok(stdout.includes('42\n'), `Expected stdout to contain "42", got ${stdout}`);
}));
