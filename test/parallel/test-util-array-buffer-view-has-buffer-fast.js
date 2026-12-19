// Flags: --expose-internals --no-warnings --allow-natives-syntax
'use strict';

// arrayBufferViewHasBuffer() has a fast API variant, which returns the same
// results as the slow one.

const common = require('../common');
const assert = require('assert');
const { internalBinding } = require('internal/test/binding');
const { arrayBufferViewHasBuffer } = internalBinding('util');

function testFast() {
  // A small typed array created without a buffer is on the heap.
  assert.strictEqual(arrayBufferViewHasBuffer(new Uint8Array(16)), false);
  assert.strictEqual(
    arrayBufferViewHasBuffer(new Uint8Array(new ArrayBuffer(16))), true);
}

eval('%PrepareFunctionForOptimization(testFast)');
testFast();
eval('%OptimizeFunctionOnNextCall(testFast)');
testFast();

// Reading the buffer of an on-heap typed array gives it one.
const onHeap = new Uint8Array(16);
assert.strictEqual(arrayBufferViewHasBuffer(onHeap), false);
assert.strictEqual(onHeap.buffer.byteLength, 16);
assert.strictEqual(arrayBufferViewHasBuffer(onHeap), true);
assert.strictEqual(arrayBufferViewHasBuffer(new DataView(new ArrayBuffer(4))),
                   true);

if (common.isDebug) {
  const { getV8FastApiCallCount } = internalBinding('debug');
  assert.strictEqual(
    getV8FastApiCallCount('util.arrayBufferViewHasBuffer'), 2);
}
