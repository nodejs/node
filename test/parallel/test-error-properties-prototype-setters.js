'use strict';

// Errors created in C++ must get their properties (code, input, errno, ...)
// as own data properties, without running setters for those names found
// on the prototype chain. Such a setter would run user code in the middle
// of the binding, see values such as a URL with credentials, and leave the
// error without the property. If it threw, the process would abort.
//
// Errors created in JavaScript (such as AssertionError) assign these names
// normally, so the setters record which object they were called on and then
// define the property, and the test checks that the errors created by the
// bindings were never passed to a setter.

require('../common');
const assert = require('assert');
const fs = require('fs');
const path = require('path');

const viaSetter = new WeakSet();
const names = ['code', 'input', 'base', 'errno', 'syscall', 'path', 'dest'];
for (const proto of [Object.prototype, Error.prototype, TypeError.prototype]) {
  for (const name of names) {
    // eslint-disable-next-line accessor-pairs
    Object.defineProperty(proto, name, {
      __proto__: null,
      set(value) {
        viaSetter.add(this);
        Object.defineProperty(this, name, {
          __proto__: null,
          value,
          writable: true,
          enumerable: true,
          configurable: true,
        });
      },
      configurable: true,
    });
  }
}

function assertOwn(err, props) {
  assert.ok(!viaSetter.has(err), 'a prototype setter was called');
  for (const [name, value] of Object.entries(props)) {
    assert.ok(Object.hasOwn(err, name), `missing own property ${name}`);
    assert.strictEqual(err[name], value);
  }
}

// ERR_* errors from node_errors.h, and the input/base set by the URL binding.
assert.throws(() => new URL('https://user:secret@[bad'), (err) => {
  assertOwn(err, {
    code: 'ERR_INVALID_URL',
    input: 'https://user:secret@[bad',
  });
  return true;
});
assert.throws(() => new URL('/x', 'not a url'), (err) => {
  assertOwn(err, { code: 'ERR_INVALID_URL', input: '/x', base: 'not a url' });
  return true;
});

// UVException from src/api/exceptions.cc. fs.renameSync() is used rather
// than process.chdir() because it is also available in Workers. The paths
// are resolved because on Windows fs reports them with the drive letter.
{
  const src = path.resolve('/definitely/does/not/exist');
  const dest = path.resolve('/definitely/does/not/exist/either');
  assert.throws(() => fs.renameSync(src, dest), (err) => {
    assertOwn(err, { code: 'ENOENT', syscall: 'rename', path: src, dest });
    assert.ok(Object.hasOwn(err, 'errno'));
    return true;
  });
}
