'use strict';

// Refs: https://github.com/nodejs/node/issues/43074
// Output that is written while the REPL waits for input ends up after the
// prompt. The prompt should be displayed again below it, as happens for
// uncaught errors.

const common = require('../common');
const assert = require('assert');
const { spawn } = require('child_process');

const child = spawn(process.execPath, [
  '-e',
  'require("repl").start({ terminal: true, useGlobal: true })',
], {
  env: { ...process.env, TERM: 'xterm', NODE_REPL_HISTORY: '' },
  stdio: ['pipe', 'pipe', 'inherit'],
});

let output = '';
child.stdout.setEncoding('utf8');
child.stdout.on('data', (chunk) => {
  output += chunk;
  if (output.includes('async output\n')) {
    // Leave some time for the prompt to be displayed again.
    setTimeout(() => child.kill(), common.platformTimeout(500));
  }
});

child.stdin.write(
  'setTimeout(() => console.log(["async", "output"].join(" ")), 200);\n');

child.on('close', common.mustCall(() => {
  const [, afterOutput] = output.split('async output\n');
  assert.ok(afterOutput.includes('> '),
            `The prompt was not displayed again: ${JSON.stringify(output)}`);
}));
