'use strict';

// Starts waiting for the lock on the file at workerData and reports it.

const fs = require('fs');
const { parentPort, workerData } = require('worker_threads');

fs.lock(fs.openSync(workerData, 'r+'), () => {});
parentPort.postMessage('waiting');
