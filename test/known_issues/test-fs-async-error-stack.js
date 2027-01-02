'use strict';

// Refs: https://github.com/nodejs/node/issues/30944
// Errors from asynchronous fs operations should have stack frames, like the
// errors from their synchronous counterparts.

const common = require('../common');
const assert = require('assert');
const fs = require('fs');
const tmpdir = require('../common/tmpdir');

const missing = tmpdir.resolve('does-not-exist');

assert.throws(() => fs.readFileSync(missing), (err) => {
  assert.match(err.stack, /\n {4}at /);
  return true;
});

fs.readFile(missing, common.mustCall((err) => {
  assert.strictEqual(err.code, 'ENOENT');
  assert.match(err.stack, /\n {4}at /);
}));
