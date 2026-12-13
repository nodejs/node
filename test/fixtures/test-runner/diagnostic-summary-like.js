'use strict';
const { test } = require('node:test');

test('top level', (t) => {
  t.diagnostic('pass 42');
  t.diagnostic('duration_ms 0');
});
