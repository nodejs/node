'use strict';

// Refs: https://github.com/nodejs/node/issues/43397
// `--eval` and `--print` should accept code that starts with a dash.

require('../common');
const assert = require('assert');
const { spawnSync } = require('child_process');

const child = spawnSync(process.execPath, ['-pe', '-42'], { encoding: 'utf8' });
assert.strictEqual(child.stderr, '');
assert.strictEqual(child.stdout.trim(), '-42');
assert.strictEqual(child.status, 0);
