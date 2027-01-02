'use strict';

// Refs: https://github.com/nodejs/node/issues/30039
// `--use-strict` should apply strict mode to the main script.

require('../common');
const assert = require('assert');
const { spawnSync } = require('child_process');
const fs = require('fs');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();
const script = tmpdir.resolve('sloppy.js');
fs.writeFileSync(script, 'undeclared = 1;\n');

const child = spawnSync(process.execPath, ['--use-strict', script],
                        { encoding: 'utf8' });
assert.strictEqual(child.signal, null);
assert.match(child.stderr, /ReferenceError: undeclared is not defined/);
assert.strictEqual(child.status, 1);
