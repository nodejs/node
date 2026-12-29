// Flags: --experimental-random --expose-internals --no-warnings --allow-natives-syntax --js-immutable-arraybuffer
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { internalBinding } = require('internal/test/binding');
const binding = internalBinding('random');

const { fill, init, kNormal, kStateSize } = binding;

function testInit(state, seed, stream) {
  init(state, kNormal, seed, stream, 0, 1, 0);
}

function testFill(state, out) {
  fill(state, undefined, out, 0, 64);
}

function run() {
  // The largest seed makes sure that all 64 bits arrive.
  const state = new Uint8Array(kStateSize);
  const out = new Float64Array(64);
  testInit(state, 2n ** 64n - 1n, 0);
  testFill(state, out);
  return out;
}

eval('%PrepareFunctionForOptimization(testInit)');
eval('%PrepareFunctionForOptimization(testFill)');
const slow = run();
eval('%OptimizeFunctionOnNextCall(testInit)');
eval('%OptimizeFunctionOnNextCall(testFill)');
const fast = run();
assert.deepStrictEqual(fast, slow);

// Errors that are thrown by the fast call.
const state = new Uint8Array(kStateSize);
testInit(state, 1n, 0);
const before = state.slice();
const immutable = new Float64Array(
  new Float64Array(64).buffer.transferToImmutable());
assert.throws(() => testFill(state, immutable),
              { code: 'ERR_INVALID_ARG_VALUE' });
assert.deepStrictEqual(state, before);
assert.ok(immutable.every((value) => value === 0));

if (common.isDebug) {
  const { getV8FastApiCallCount } = internalBinding('debug');
  assert.strictEqual(getV8FastApiCallCount('random.init'), 2);
  assert.strictEqual(getV8FastApiCallCount('random.fill'), 2);
}
