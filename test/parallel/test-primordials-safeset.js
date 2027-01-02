// Flags: --expose-internals
'use strict';

const { mustNotCall } = require('../common');
const assert = require('assert');

const {
  ArrayIteratorPrototype,
  SafeSet,
  SafeStringIterator,
  SetPrototypeAdd,
} = require('internal/test/binding').primordials;

function assertContents(set, expected) {
  assert.strictEqual(set.size, expected.length);
  let index = 0;
  // `SafeSet` iteration does not use the array iteration protocol.
  for (const value of set) {
    assert.strictEqual(value, expected[index++]);
  }
  assert.strictEqual(index, expected.length);
}

const originalSymbolIterator =
  Object.getOwnPropertyDescriptor(Array.prototype, Symbol.iterator);
const originalNext =
  Object.getOwnPropertyDescriptor(ArrayIteratorPrototype, 'next');
const originalAdd = Object.getOwnPropertyDescriptor(Set.prototype, 'add');

const sparse = [1, , 3]; // eslint-disable-line no-sparse-arrays
const ownIterator = [1, 2, 3];
ownIterator[Symbol.iterator] = mustNotCall('own [Symbol.iterator]');

const results = {};

// Do not run assertions while the prototypes are modified, since `assert` might
// rely on them.
Object.defineProperty(Array.prototype, Symbol.iterator, {
  __proto__: null,
  configurable: true,
  value: mustNotCall('%Array.prototype%[Symbol.iterator]'),
});
Object.defineProperty(ArrayIteratorPrototype, 'next', {
  __proto__: null,
  configurable: true,
  value: mustNotCall('%ArrayIteratorPrototype%.next'),
});
Object.defineProperty(Set.prototype, 'add', {
  __proto__: null,
  configurable: true,
  value: mustNotCall('%Set.prototype%.add'),
});

try {
  results.empty = new SafeSet([]);
  results.array = new SafeSet([1, 2, 2, 3]);
  results.sparse = new SafeSet(sparse);
  results.ownIterator = new SafeSet(ownIterator);
} finally {
  Object.defineProperty(Array.prototype, Symbol.iterator, originalSymbolIterator);
  Object.defineProperty(ArrayIteratorPrototype, 'next', originalNext);
  Object.defineProperty(Set.prototype, 'add', originalAdd);
}

assertContents(results.empty, []);
assertContents(results.array, [1, 2, 3]);
assertContents(results.sparse, [1, undefined, 3]);
assertContents(results.ownIterator, [1, 2, 3]);

// Nullish and non-array iterables behave as they do with `Set`.
assertContents(new SafeSet(), []);
assertContents(new SafeSet(undefined), []);
assertContents(new SafeSet(null), []);
assertContents(new SafeSet(new Set([1, 2])), [1, 2]);
assertContents(new SafeSet(new SafeSet([1, 2])), [1, 2]);
assertContents(new SafeSet(new SafeStringIterator('ab')), ['a', 'b']);
assert.throws(() => new SafeSet(1), TypeError);
assert.throws(() => new SafeSet({}), TypeError);

// The result is a genuine `Set`.
{
  const set = new SafeSet([1]);
  SetPrototypeAdd(set, 2);
  assertContents(set, [1, 2]);
}
