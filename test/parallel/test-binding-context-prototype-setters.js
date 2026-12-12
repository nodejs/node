'use strict';

// Some bindings report errors by filling in a plain context object passed
// in from JavaScript (errno, code, syscall, ...), from which the error is
// then created in JavaScript. The bindings must define those properties
// without running setters for those names found on the context object's
// prototype chain.
//
// The JavaScript that creates the error from the context may assign these
// names on the error normally, so the setters record which objects they
// were called on, and the test checks that none of them was a context
// object (all of which are plain objects, not errors).

require('../common');
const assert = require('assert');
const fs = require('fs');
const os = require('os');

const calledOn = [];
for (const name of ['errno', 'code', 'syscall', 'message', 'path', 'dest']) {
  // eslint-disable-next-line accessor-pairs
  Object.defineProperty(Object.prototype, name, {
    __proto__: null,
    set(value) {
      calledOn.push(this);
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

function assertNoContextSetterCalls() {
  for (const target of calledOn) {
    assert.ok(target instanceof Error,
              'a prototype setter was called on a binding context object');
  }
  calledOn.length = 0;
}

// fs: SyncCall() in node_file-inl.h.
assert.throws(() => fs.writeSync(2 ** 30, Buffer.from('x')), {
  code: 'EBADF',
  syscall: 'write',
});
assertNoContextSetterCalls();

// os: Environment::CollectUVExceptionInfo() in env.cc.
assert.throws(() => os.setPriority(2 ** 30, 0), {
  code: 'ERR_SYSTEM_ERROR',
});
assertNoContextSetterCalls();
