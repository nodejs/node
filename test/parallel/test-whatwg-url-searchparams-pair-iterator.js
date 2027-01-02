'use strict';

const common = require('../common');
const assert = require('assert');

// An array pair's iterator determines the key and value, not its indices.
const pair = ['a', 'b'];
Object.defineProperty(pair, Symbol.iterator, {
  get: common.mustCall(() => {
    return common.mustCall(function*() {
      assert.strictEqual(this, pair);
      yield 'x';
      yield 'y';
    });
  }),
});

const params = new URLSearchParams([pair]);
assert.strictEqual(params.toString(), 'x=y');

// The iterator can yield two values even when the array is empty.
const empty = [];
empty[Symbol.iterator] = function*() {
  yield 'k';
  yield 'v';
};
assert.strictEqual(new URLSearchParams([empty]).toString(), 'k=v');
