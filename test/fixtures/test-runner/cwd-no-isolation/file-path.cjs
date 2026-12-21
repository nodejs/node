'use strict';
const assert = require('node:assert');
const { test } = require('node:test');

test('filePath', (t) => {
  assert.strictEqual(t.filePath, __filename);
});
