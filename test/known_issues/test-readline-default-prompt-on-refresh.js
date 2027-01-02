'use strict';

// Refs: https://github.com/nodejs/node/issues/12606
// An interface that never calls `rl.prompt()` does not display the default
// prompt until something refreshes the line, at which point it suddenly
// appears. Whether the prompt is visible should not depend on a refresh.

require('../common');
const assert = require('assert');
const readline = require('readline');
const { PassThrough } = require('stream');

const input = new PassThrough();
const output = new PassThrough();
output.setEncoding('utf8');

const rl = readline.createInterface({ input, output, terminal: true });

rl.write('ab');
const before = output.read() ?? '';
assert.match(before, /ab/);

rl.write(null, { name: 'backspace' });
const after = output.read() ?? '';
rl.close();

assert.strictEqual(after.includes('> '), before.includes('> '));
