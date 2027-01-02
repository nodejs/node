'use strict';

// Refs: https://github.com/nodejs/node/issues/49726
// Dynamic `import()` should work in code that is evaluated by passing `eval`
// directly to a promise reaction.

const common = require('../common');
const assert = require('assert');
const fs = require('fs');

Promise.resolve('import("node:fs")')
  .then(eval)
  .then((ns) => assert.strictEqual(ns.default, fs))
  .then(common.mustCall());
