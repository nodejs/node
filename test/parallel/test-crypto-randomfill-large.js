'use strict';
const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

// Filling a buffer larger than 4 GiB with the default size used to abort
// the process: the JS layer passes the remaining byte length through
// unchecked, and the native layer asserted that it fits in a Uint32.
// Allocating and touching 4 GiB needs a machine with plenty of memory.
const os = require('os');
if (os.totalmem() < 16 * 1024 ** 3)
  common.skip('not enough memory for a 4 GiB buffer');

const assert = require('assert');
const { randomFill, randomFillSync } = require('crypto');

const buf = Buffer.allocUnsafe(2 ** 32);

randomFillSync(buf);
// The last byte is beyond the Uint32 range; it must have been filled.
// (A single random byte can be zero, so check a small tail window.)
assert.ok(buf.subarray(buf.length - 16).some((byte) => byte !== 0));

randomFill(buf, 0, undefined, common.mustCall((err) => {
  assert.ifError(err);
  assert.ok(buf.subarray(buf.length - 16).some((byte) => byte !== 0));
}));
