'use strict';

// Refs: https://github.com/nodejs/node/issues/58654
// Files should not be excluded from the coverage report because of the name of
// a directory that is outside of the project.

const common = require('../common');

common.skipIfInspectorDisabled();

const assert = require('assert');
const { spawnSync } = require('child_process');
const fs = require('fs');
const os = require('os');
const path = require('path');

// Do not use `common/tmpdir`. Its path contains a directory that starts with a
// dot, which prevents the default exclude pattern from matching.
// eslint-disable-next-line no-restricted-syntax
const root = fs.mkdtempSync(path.join(fs.realpathSync(os.tmpdir()), 'node-'));
process.on('exit', () => fs.rmSync(root, { recursive: true, force: true }));

const cwd = path.join(root, 'test', 'project');
fs.mkdirSync(cwd, { recursive: true });
fs.writeFileSync(path.join(cwd, 'i.js'), 'require("node:test")("foo", () => {});');

const env = { ...process.env };
delete env.NODE_TEST_CONTEXT;
const { stdout } = spawnSync(process.execPath, [
  '--experimental-test-coverage', '--test-reporter=tap', '--test', 'i.js',
], { cwd, encoding: 'utf8', env });
assert.match(stdout, /start of coverage report/);
assert.match(stdout, /^# i\.js +\|/m);
