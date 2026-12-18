'use strict';

// Run with UV_THREADPOOL_SIZE=1. Pending lock waits on the file at
// process.argv[2] must not stop other fs calls from running.

const assert = require('assert');
const fs = require('fs');

const file = process.argv[2];
const holder = fs.openSync(file, 'r+');
fs.lockSync(holder);
for (let i = 0; i < 4; i++) {
  const fd = fs.openSync(file, 'r+');
  fs.lock(fd, (err) => {
    assert.ifError(err);
    fs.closeSync(fd);
  });
}
fs.readFile(__filename, () => {
  fs.unlockSync(holder);
  console.log('ok');
});
setTimeout(() => {
  console.log('blocked');
  process.exit(1);
}, 10_000).unref();
