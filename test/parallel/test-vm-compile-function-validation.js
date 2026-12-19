'use strict';

require('../common');
const assert = require('node:assert');
const vm = require('node:vm');

// Non-object elements (including null, undefined, and unset sparse holes) must
// throw ERR_INVALID_ARG_TYPE instead of aborting in C++.
assert.throws(() => {
  vm.compileFunction('return 1', [], { contextExtensions: [null] });
}, {
  name: 'TypeError',
  code: 'ERR_INVALID_ARG_TYPE',
  message: /options\.contextExtensions\[0\]/,
});

assert.throws(() => {
  vm.compileFunction('return 1', [], { contextExtensions: [undefined] });
}, {
  name: 'TypeError',
  code: 'ERR_INVALID_ARG_TYPE',
  message: /options\.contextExtensions\[0\]/,
});

assert.throws(() => {
  vm.compileFunction('return 1', [], { contextExtensions: new Array(1) });
}, {
  name: 'TypeError',
  code: 'ERR_INVALID_ARG_TYPE',
  message: /options\.contextExtensions\[0\]/,
});

assert.throws(() => {
  // eslint-disable-next-line no-sparse-arrays
  vm.compileFunction('return 1', [], { contextExtensions: [{ a: 1 }, , { b: 2 }] });
}, {
  name: 'TypeError',
  code: 'ERR_INVALID_ARG_TYPE',
  message: /options\.contextExtensions\[1\]/,
});

// Getters on params / contextExtensions must only be read once so values
// cannot change type between JS validation and C++ compilation.
{
  let reads = 0;
  const params = [];
  Object.defineProperty(params, 0, {
    enumerable: true,
    configurable: true,
    get() {
      return ++reads <= 1 ? 'x' : 42;
    },
  });

  const fn = vm.compileFunction('return x + 1', params);
  assert.strictEqual(reads, 1);
  assert.strictEqual(fn(41), 42);
}

{
  let reads = 0;
  const contextExtensions = [];
  Object.defineProperty(contextExtensions, 0, {
    enumerable: true,
    configurable: true,
    get() {
      return ++reads <= 1 ? { a: 5 } : null;
    },
  });

  const fn = vm.compileFunction('return a', [], { contextExtensions });
  assert.strictEqual(reads, 1);
  assert.strictEqual(fn(), 5);
}

// Appending an invalid element inside a contextExtensions getter or mutating
// already-validated params must not reach C++ with unchecked entries.
{
  const contextExtensions = [];
  Object.defineProperty(contextExtensions, 0, {
    enumerable: true,
    configurable: true,
    get() {
      contextExtensions.push(null);
      return { a: 5 };
    },
  });

  const fn = vm.compileFunction('return a', [], { contextExtensions });
  assert.strictEqual(fn(), 5);
}

{
  const params = ['x'];
  const contextExtensions = [];
  Object.defineProperty(contextExtensions, 0, {
    enumerable: true,
    configurable: true,
    get() {
      params[0] = 42;
      return { y: 10 };
    },
  });

  const fn = vm.compileFunction('return x + y', params, { contextExtensions });
  assert.strictEqual(fn(32), 42);
}

// Defining snapshot elements with own data properties avoids Array.prototype
// accessor interference.
{
  let setterCalls = 0;
  Object.defineProperty(Array.prototype, 0, {
    configurable: true,
    get() {
      return undefined;
    },
    set() {
      setterCalls++;
    },
  });
  try {
    const fn = vm.compileFunction('return a + b', ['b'], {
      contextExtensions: [{ a: 7 }],
    });
    assert.strictEqual(setterCalls, 0);
    assert.strictEqual(fn(3), 10);
  } finally {
    delete Array.prototype[0];
  }
}
