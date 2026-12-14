'use strict';

// This tests heap snapshot integration of a pending random prime job: the
// reported size of the prime must be its size in bytes, not in bits.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const { generatePrime } = require('crypto');
const { validateByRetainingPath } = require('../common/heap');

const bits = 2048;
generatePrime(bits, common.mustSucceed());

const primes = validateByRetainingPath('Node / RandomPrimeJob', [
  { node_name: 'Node / RandomPrimeConfig', edge_name: 'params' },
  { node_name: 'Node / prime', edge_name: 'prime' },
]);
assert.strictEqual(primes.length, 1);
assert.strictEqual(primes[0].self_size, bits / 8);
