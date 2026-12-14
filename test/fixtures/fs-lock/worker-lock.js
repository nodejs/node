'use strict';

// Opens the file at workerData separately from the main thread, reports
// whether tryLockSync() succeeds, then waits for the lock.

const fs = require('fs');
const { parentPort, workerData } = require('worker_threads');

const fd = fs.openSync(workerData, 'r+');
parentPort.postMessage(fs.tryLockSync(fd));
fs.lock(fd, () => parentPort.postMessage('locked'));
