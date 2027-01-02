'use strict';

// An aborted wait for the lock on the file at process.argv[2] must not keep
// the process alive.

const fs = require('fs');

const file = process.argv[2];
fs.lockSync(fs.openSync(file, 'r+'));
fs.promises.open(file, 'r+').then((fh) => {
  const controller = new AbortController();
  const pending = fh.lock({ signal: controller.signal });
  setTimeout(() => controller.abort(), 20);
  return pending.catch((err) => console.log(err.name));
});
