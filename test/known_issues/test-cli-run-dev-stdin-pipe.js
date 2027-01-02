'use strict';

// Refs: https://github.com/nodejs/node/issues/54200
// It should be possible to run /dev/stdin as a script if stdin is a pipe.

const common = require('../common');

if (!common.isLinux)
  common.skip('the issue is specific to Linux');

const assert = require('assert');
const { spawnSync } = require('child_process');

const [cmd, opts] = common.escapePOSIXShell`echo "console.log(1)" | "${process.execPath}" /dev/stdin`;
const child = spawnSync('/bin/sh', ['-c', cmd], { ...opts, encoding: 'utf8' });
assert.strictEqual(child.stderr, '');
assert.strictEqual(child.stdout, '1\n');
