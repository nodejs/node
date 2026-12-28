'use strict';

const common = require('../common');
const assert = require('node:assert/strict');
const { spawn } = require('node:child_process');

// A reader like head(1) can close the pipe before the declaration is written.
const child = spawn(process.execPath, ['--print-types']);
child.stdout.destroy();
let stderr = '';
child.stderr.setEncoding('utf8');
child.stderr.on('data', (chunk) => { stderr += chunk; });
child.on('close', common.mustCall((code, signal) => {
  assert.strictEqual(signal, null);
  assert.strictEqual(code, 0, stderr);
  assert.strictEqual(stderr, '');
}));
