'use strict';
const common = require('../common');
// Copy offsets above 4 GiB must retain their high bits, including for views
// and overlapping copies within the same backing store.
const assert = require('node:assert');

const boundary = 2 ** 32;
common.skipIf32Bits();

let large;
try {
  large = Buffer.allocUnsafe(boundary + 32);
} catch (error) {
  if (error.code === 'ERR_MEMORY_ALLOCATION_FAILED' ||
      /Array buffer allocation failed/.test(error.message)) {
    common.skip('insufficient space for Buffer.allocUnsafe');
  }
  throw error;
}
const bytes = Buffer.from([1, 2, 3, 4, 5, 6, 7, 8]);
large.fill(0, 0, 32);
bytes.copy(large, boundary + 1);

// A partial copy must not wrap the source offset to the first few bytes.
const target = Buffer.alloc(6);
assert.strictEqual(large.copy(target, 0, boundary + 2, boundary + 8), 6);
assert.deepStrictEqual(target, bytes.subarray(1, 7));

// A partial source must not wrap the destination offset either.
large.fill(0, boundary, boundary + 32);
assert.strictEqual(bytes.copy(large, boundary + 2, 1, 7), 6);
assert.deepStrictEqual(large.subarray(boundary + 2, boundary + 8), bytes.subarray(1, 7));
assert.deepStrictEqual(large.subarray(0, 8), Buffer.alloc(8));

// TypedArray#set must retain memmove semantics for overlapping ranges.
bytes.copy(large, boundary);
assert.strictEqual(large.copy(large, boundary + 2, boundary, boundary + 6), 6);
assert.deepStrictEqual(large.subarray(boundary, boundary + 8),
                       Buffer.from([1, 2, 1, 2, 3, 4, 5, 6]));

// Include the view's byte offset when copying from a sliced Buffer.
bytes.copy(large, boundary + 8);
const view = large.subarray(8);
assert.strictEqual(view.copy(target, 0, boundary, boundary + 6), 6);
assert.deepStrictEqual(target, bytes.subarray(0, 6));
