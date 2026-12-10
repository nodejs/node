'use strict';
const { test } = require('node:test');

test('exits before completing', () => {
  process.exit(2);
});
