'use strict';

// The error thrown when WASI initialization fails must get its properties
// as own data properties, without running setters for those names found on
// the prototype chain.

const common = require('../common');
const assert = require('assert');
const { WASI } = require('wasi');

for (const name of ['errno', 'code', 'syscall']) {
  // eslint-disable-next-line accessor-pairs
  Object.defineProperty(Error.prototype, name, {
    __proto__: null,
    set: common.mustNotCall(`setter for ${name}`),
    configurable: true,
  });
}

assert.throws(() => {
  new WASI({
    version: 'preview1',
    preopens: { '/sandbox': '/definitely/does/not/exist' },
  });
}, (err) => {
  for (const name of ['errno', 'code', 'syscall']) {
    assert.ok(Object.hasOwn(err, name), `missing own property ${name}`);
  }
  assert.strictEqual(err.code, 'UVWASI_ENOENT');
  assert.strictEqual(err.syscall, 'uvwasi_init');
  return true;
});
