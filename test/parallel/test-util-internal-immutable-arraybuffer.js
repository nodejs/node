// Flags: --js-immutable-arraybuffer --expose-internals --allow-natives-syntax --no-warnings
'use strict';

const common = require('../common');
const assert = require('assert');
const util = require('util');
const vm = require('vm');
const { internalBinding } = require('internal/test/binding');
const { isImmutableArrayBuffer } = internalBinding('util');

if (typeof ArrayBuffer.prototype.transferToImmutable !== 'function')
  common.skip('ArrayBuffer.prototype.transferToImmutable is not available');

const immutable = new ArrayBuffer(8).transferToImmutable();

assert.strictEqual(isImmutableArrayBuffer(immutable), true);
assert.strictEqual(isImmutableArrayBuffer(
  vm.runInNewContext('new ArrayBuffer(8).transferToImmutable()')), true);

for (const value of [
  new ArrayBuffer(8),
  new SharedArrayBuffer(8),
  new Uint8Array(immutable),
  new DataView(immutable),
  { __proto__: ArrayBuffer.prototype },
  { [Symbol.toStringTag]: 'ArrayBuffer' },
  undefined,
  null,
  8,
]) {
  assert.strictEqual(isImmutableArrayBuffer(value), false);
}

assert.strictEqual('isImmutableArrayBuffer' in util.types, false);
assert.strictEqual('isImmutableArrayBuffer' in require('util/types'), false);

{
  function testIsImmutableArrayBuffer(input) {
    return isImmutableArrayBuffer(input);
  }

  eval('%PrepareFunctionForOptimization(testIsImmutableArrayBuffer)');
  testIsImmutableArrayBuffer(immutable);
  eval('%OptimizeFunctionOnNextCall(testIsImmutableArrayBuffer)');
  assert.strictEqual(testIsImmutableArrayBuffer(immutable), true);
  assert.strictEqual(testIsImmutableArrayBuffer(new ArrayBuffer(8)), false);

  if (common.isDebug) {
    const { getV8FastApiCallCount } = internalBinding('debug');
    assert.strictEqual(getV8FastApiCallCount('util.isImmutableArrayBuffer'), 2);
  }
}
