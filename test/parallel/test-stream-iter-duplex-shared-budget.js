// Flags: --experimental-stream-iter
'use strict';

// duplex() validates a shared budget even when both directions override it.

require('../common');
const assert = require('assert');
const { duplex } = require('stream/iter');

assert.throws(() => duplex({ budget: 0, a: { budget: 1 }, b: { budget: 1 } }),
              { name: 'RangeError', code: 'ERR_OUT_OF_RANGE' });
assert.throws(() => duplex({ budget: 0, a: { budget: 1 } }),
              { name: 'RangeError', code: 'ERR_OUT_OF_RANGE' });
assert.throws(() => duplex({ budget: 0 }),
              { name: 'RangeError', code: 'ERR_OUT_OF_RANGE' });

assert.throws(() => duplex({ a: { budget: 0 } }),
              { name: 'RangeError', code: 'ERR_OUT_OF_RANGE' });
assert.throws(() => duplex({ budget: 1, b: { budget: 0 } }),
              { name: 'RangeError', code: 'ERR_OUT_OF_RANGE' });

// Valid budgets are accepted.
assert.strictEqual(
  duplex({ budget: 1, a: { budget: 2 }, b: { budget: 3 } }).length, 2);
assert.strictEqual(duplex({ a: { budget: 2 } }).length, 2);
