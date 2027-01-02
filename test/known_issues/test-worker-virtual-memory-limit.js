'use strict';

// Refs: https://github.com/nodejs/node/issues/25933
// Failing to reserve virtual memory for a new worker should result in an error
// event on that worker, and not abort the whole process.

const common = require('../common');

if (!common.isLinux)
  common.skip('requires support for limiting the virtual memory size');

const assert = require('assert');
const { spawnSync } = require('child_process');
const { Worker } = require('worker_threads');

if (process.argv[2] === 'child') {
  const workers = [];
  const stop = () => workers.forEach((worker) => worker.terminate());
  (function next() {
    if (workers.length === 200) return stop();
    const worker = new Worker('setInterval(() => {}, 1000)', { eval: true });
    workers.push(worker);
    worker.on('online', next);
    worker.on('error', stop);
  })();
  return;
}

const [cmd, opts] = common.escapePOSIXShell`ulimit -v 8388608 && exec "${process.execPath}" "${__filename}" child`;
const child = spawnSync('/bin/sh', ['-c', cmd], { ...opts, encoding: 'utf8' });
assert.strictEqual(child.signal, null, child.stderr);
assert.strictEqual(child.status, 0, child.stderr);
