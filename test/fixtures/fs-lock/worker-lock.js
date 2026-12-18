'use strict';

// Opens the file at workerData separately from the main thread, reports
// whether tryLockSync() succeeds, then waits for the lock and holds it.

const fs = require('fs');
const { parentPort, workerData } = require('worker_threads');

const fd = fs.openSync(workerData, 'r+');
parentPort.postMessage(fs.tryLockSync(fd));
fs.lock(fd, () => {
  parentPort.postMessage('locked');
  // Stay alive until the parent terminates this worker. Exiting would close
  // the fd and release the lock.
  setInterval(() => {}, 1000);
});
