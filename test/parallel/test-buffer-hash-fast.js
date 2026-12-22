// Flags: --expose-internals --no-warnings --allow-natives-syntax
'use strict';

const common = require('../common');
const assert = require('assert');
const { Buffer, rapidHash, sipHash13, sipHash24 } = require('buffer');

const key = Buffer.alloc(16, 1);
// Uses all 64 bits, to check that no precision is lost in fast calls.
const seed = 0xfedcba9876543211n;
const buffer = Buffer.from('hello \u20ac');

function testFastRapidHash(input) {
  return rapidHash(input, seed);
}

function testFastSipHash13(input, key) {
  return sipHash13(input, key);
}

function testFastSipHash24(input, key) {
  return sipHash24(input, key);
}

const rapid = testFastRapidHash(buffer);
const sip13 = testFastSipHash13(buffer, key);
const sip24 = testFastSipHash24(buffer, key);

eval('%PrepareFunctionForOptimization(rapidHash)');
assert.strictEqual(testFastRapidHash(buffer), rapid);
eval('%OptimizeFunctionOnNextCall(rapidHash)');
assert.strictEqual(testFastRapidHash(buffer), rapid);
assert.strictEqual(testFastRapidHash('hello \u20ac'), rapid);

eval('%PrepareFunctionForOptimization(sipHash13)');
assert.strictEqual(testFastSipHash13(buffer, key), sip13);
eval('%OptimizeFunctionOnNextCall(sipHash13)');
assert.strictEqual(testFastSipHash13(buffer, key), sip13);
assert.strictEqual(testFastSipHash13('hello \u20ac', key), sip13);

eval('%PrepareFunctionForOptimization(sipHash24)');
assert.strictEqual(testFastSipHash24(buffer, key), sip24);
eval('%OptimizeFunctionOnNextCall(sipHash24)');
assert.strictEqual(testFastSipHash24(buffer, key), sip24);
assert.strictEqual(testFastSipHash24('hello \u20ac', key), sip24);

// Errors can be thrown from fast calls.
assert.throws(() => testFastSipHash13(buffer, Buffer.alloc(15)), {
  code: 'ERR_INVALID_ARG_VALUE',
});
assert.throws(() => testFastSipHash24(buffer, Buffer.alloc(15)), {
  code: 'ERR_INVALID_ARG_VALUE',
});

if (common.isDebug) {
  const { internalBinding } = require('internal/test/binding');
  const { getV8FastApiCallCount } = internalBinding('debug');
  assert.strictEqual(getV8FastApiCallCount('buffer.rapidHash'), 2);
  assert.strictEqual(getV8FastApiCallCount('buffer.sipHash13'), 3);
  assert.strictEqual(getV8FastApiCallCount('buffer.sipHash24'), 3);
}

// Fast calls can flatten strings, which allocates and can trigger garbage
// collection.
for (let i = 0; i < 1000; i++) {
  for (const [last, lastBytes] of [
    ['a', [0x61]],
    ['\u00e9', [0xc3, 0xa9]],
    ['\u20ac', [0xe2, 0x82, 0xac]],
    ['\ud800', [0xed, 0xa0, 0x80]],
  ]) {
    const bytes = Buffer.from([
      ...Buffer.from(`${i}`.padEnd(2000, 'abc')), ...lastBytes,
    ]);
    assert.strictEqual(testFastRapidHash(`${i}`.padEnd(2000, 'abc') + last),
                       testFastRapidHash(bytes));
    assert.strictEqual(testFastSipHash13(`${i}`.padEnd(2000, 'abc') + last, key),
                       testFastSipHash13(bytes, key));
    assert.strictEqual(testFastSipHash24(`${i}`.padEnd(2000, 'abc') + last, key),
                       testFastSipHash24(bytes, key));
  }
}
