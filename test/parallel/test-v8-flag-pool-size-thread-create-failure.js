'use strict';
const common = require('../common');

// Startup should not hang when some of the V8 platform worker threads
// cannot be created.
// Refs: https://github.com/nodejs/node/issues/68354

if (!common.isLinux) {
  common.skip('RLIMIT_AS is only enforced on Linux');
}

if (common.isASan) {
  common.skip('ASan reserves too much address space');
}

const assert = require('assert');
const { spawnSync } = require('child_process');

// Every thread stack takes 256 MB of address space and the process may only
// use 2 GB of it, so not all of the 16 platform workers can be created.
// The child may still run out of memory later, only the hang matters here.
const child = spawnSync('/bin/sh', [
  '-c',
  'ulimit -c 0 && ulimit -s 262144 && ulimit -v 2097152 && ' +
    'exec "$0" --v8-pool-size=16 -e 0',
  process.execPath,
], { timeout: common.platformTimeout(60_000) });

assert.ifError(child.error);
