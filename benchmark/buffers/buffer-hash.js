'use strict';

const common = require('../common.js');
const { Buffer, rapidHash, sipHash13, sipHash24 } = require('node:buffer');
const assert = require('node:assert');

const methods = { rapidHash, sipHash13, sipHash24 };

// If available, include the OpenSSL implementation of SipHash-2-4, which returns
// the same hashes as sipHash24(), for comparison.
if (process.versions.openssl) {
  const { createMac, getMacs } = require('node:crypto');
  if (getMacs?.().includes('siphash')) {
    const options = { outputLength: 8 };
    methods.opensslSipHash24 = (input, key) => {
      const mac = createMac('siphash', key, options);
      mac.update(input);
      return mac.final().readBigUInt64LE();
    };
  }
}

const bench = common.createBenchmark(main, {
  n: [5e6],
  length: [8, 64, 1024],
  input: ['buffer', 'ascii', 'latin1', 'twobyte'],
  method: Object.keys(methods),
});

const inputs = {
  buffer: (length) => Buffer.alloc(length, 'a'),
  ascii: (length) => 'a'.repeat(length),
  latin1: (length) => '\u00e9'.repeat(length),
  twobyte: (length) => '\u20ac'.repeat(length),
};

function main({ n, length, input, method }) {
  const data = inputs[input](length);
  const fn = methods[method];
  const arg = method === 'rapidHash' ? 1n : Buffer.alloc(16, 1);

  let result;
  bench.start();
  for (let i = 0; i < n; ++i) {
    result = fn(data, arg);
  }
  bench.end(n);
  assert.strictEqual(result, fn(data, arg));
  if (method === 'opensslSipHash24') {
    assert.strictEqual(result, sipHash24(data, arg));
  }
}
