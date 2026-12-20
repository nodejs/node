'use strict';
// The passing test leaves a ref'ed handle behind, so that only
// --test-force-exit ends the process.
const { test } = require('node:test');

test('passes', () => {
  setInterval(() => {}, 1000);
});

test('fails', () => {
  throw new Error('boom');
});
