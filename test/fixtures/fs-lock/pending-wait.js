'use strict';

// A pending wait for the lock on the file at process.argv[2] keeps the event
// loop alive until the lock is acquired.

const fs = require('fs');

const file = process.argv[2];
const holder = fs.openSync(file, 'r+');
fs.lockSync(holder);
fs.lock(fs.openSync(file, 'r+'), () => console.log('locked'));
setTimeout(() => fs.unlockSync(holder), 50).unref();
