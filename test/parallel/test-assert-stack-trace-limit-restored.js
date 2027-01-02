'use strict';

// Error.stackTraceLimit must be restored when creating an AssertionError throws.
// Refs: https://github.com/nodejs/node/issues/68764

const common = require('../common');
const assert = require('assert');

const boom = new Error('boom');
function thrower() { throw boom; }

function check(fn) {
  const limit = Error.stackTraceLimit;
  let actual;
  try {
    fn();
  } catch (err) {
    actual = err;
  }
  const limitAfter = Error.stackTraceLimit;
  // Restore the limit so that one failure does not affect the other checks.
  Error.stackTraceLimit = limit;

  assert.strictEqual(actual, boom);
  assert.strictEqual(limitAfter, limit);
}

check(common.mustCall(() => assert.strictEqual(new Proxy({}, { has: thrower }), {})));
check(() => new assert.AssertionError({ message: { toString: thrower } }));
