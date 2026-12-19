// Flags: --expose-internals --no-warnings --allow-natives-syntax
'use strict';

const common = require('../common');
const assert = require('assert');
const zlib = require('zlib');

{
  const data = Buffer.from('test');

  function testFastPath() {
    const expected = 0xf9bbbecefebab143n; // zlib.crc64nvme('test', 0n)
    // Only ArrayBufferViews take the fast path; strings use the regular
    // binding, since reading them may allocate.
    assert.strictEqual(zlib.crc64nvme(data, 0n), expected);
    // Starting values that need all the 64 bits survive the fast path.
    assert.strictEqual(zlib.crc64nvme(Buffer.alloc(0), 0xfedcba9876543210n),
                       0xfedcba9876543210n);
    return expected;
  }

  eval('%PrepareFunctionForOptimization(zlib.crc64nvme)');
  testFastPath();
  eval('%OptimizeFunctionOnNextCall(zlib.crc64nvme)');
  testFastPath();
  testFastPath();

  if (common.isDebug) {
    const { internalBinding } = require('internal/test/binding');
    const { getV8FastApiCallCount } = internalBinding('debug');
    assert.strictEqual(getV8FastApiCallCount('zlib.crc64nvme'), 4);
  }
}
