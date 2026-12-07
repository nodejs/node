'use strict';
const { test } = require('node:test');

let calls = 0;
test('differs once', (t) => {
  calls++;
  t.assert.snapshot(calls === 2 ? 'changed' : 'stable');
});

let asserts = 0;
test('extra assertion', (t) => {
  t.assert.snapshot('first');
  if (++asserts === 2) {
    t.assert.snapshot('extra');
  }
});
