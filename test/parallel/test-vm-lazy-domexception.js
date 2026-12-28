'use strict';

require('../common');
const assert = require('assert');
const vm = require('vm');

// globalThis.DOMException is a lazy property. It must also work when it is read
// for the first time from inside of a vm context.
assert.strictEqual(
  vm.runInNewContext('typeof DOMException', globalThis), 'function');
// It must be the class that is used for native errors of the main context.
assert.throws(() => structuredClone(() => {}), DOMException);
