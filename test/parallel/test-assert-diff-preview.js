'use strict';

require('../common');
const assert = require('node:assert/strict');

const actual = Array.from({ length: 1200 }, (_, index) => index);
const message = 'Unexpected array';

assert.throws(() => assert.strictEqual(actual, null, message), (error) => {
  assert(error instanceof assert.AssertionError);
  assert.strictEqual(error.actual, actual);
  assert.strictEqual(error.expected, null);
  assert.match(error.message, /^Unexpected array\n/);
  assert.match(error.message, /\.\.\. Skipped lines/);
  assert.match(error.message, /\bnull\b/);
  assert.doesNotMatch(error.message, /\b1199\b/);
  return true;
});

const full = new assert.Assert({ diff: 'full' });
assert.throws(() => full.strictEqual(actual, null, message), (error) => {
  assert(error instanceof assert.AssertionError);
  assert.doesNotMatch(error.message, /\.\.\. Skipped lines/);
  assert.match(error.message, /\b1199\b/);
  assert.match(error.message, /\bnull\b/);
  return true;
});
