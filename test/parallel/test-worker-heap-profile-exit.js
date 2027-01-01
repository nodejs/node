'use strict';

// A thread must be able to exit while a heap profile it started still runs.

const common = require('../common');
const { spawnSyncAndExitWithoutError } = require('../common/child_process');
const v8 = require('v8');
const { Worker } = require('worker_threads');

function mustExit(worker) {
  worker.on('exit', common.mustCall());
  return worker;
}

function profileWorker(onMessage, onProfiling) {
  const worker = mustExit(new Worker(`
    require('worker_threads').parentPort.once('message', () => { ${onMessage} });
  `, { eval: true, resourceLimits: { maxOldGenerationSizeMb: 16 } }));
  worker.on('online', common.mustCall(async () => {
    await worker.startHeapProfile();
    onProfiling(worker);
  }));
  return worker;
}

const post = (worker) => worker.postMessage(null);

const cases = {
  terminate() {
    profileWorker('', (worker) => worker.terminate());
  },
  drained() {
    profileWorker('', post);
  },
  exit() {
    profileWorker('process.exit()', post);
  },
  uncaught() {
    profileWorker('throw new Error("boom")', post)
      .on('error', common.expectsError({ message: 'boom' }));
  },
  outOfMemory() {
    profileWorker('const a = []; for (;;) a.push([a])', post)
      .on('error', common.expectsError({ code: 'ERR_WORKER_OUT_OF_MEMORY' }));
  },
  v8InWorker() {
    mustExit(new Worker('require("v8").startHeapProfile()', { eval: true }));
  },
  v8InMainThread() {
    v8.startHeapProfile();
  },
};

if (process.argv[2]) {
  cases[process.argv[2]]();
} else {
  // With glibc, overwrite memory on free so that a later use of it shows up.
  const env = {
    ...process.env,
    GLIBC_TUNABLES: 'glibc.malloc.perturb=165:glibc.malloc.tcache_count=0',
  };
  for (const name of Object.keys(cases)) {
    spawnSyncAndExitWithoutError(process.execPath, [__filename, name], { env });
  }
}
