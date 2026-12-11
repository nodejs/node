'use strict';
const { test } = require('node:test');

test('hangs', { repeat: 2 }, () => {
  // Tells the parent that an execution is running, so it can be interrupted.
  process.stderr.write('started\n');
  return new Promise(() => setInterval(() => {}, 1000));
});
