'use strict';

// Test: tls.DEFAULT_ECDH_CURVE behaves as an ordinary assignable export, and
// is read when each context is created.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const tls = require('tls');

assert.strictEqual(tls.DEFAULT_ECDH_CURVE, 'auto');
assert.ok(Object.keys(tls).includes('DEFAULT_ECDH_CURVE'));

for (const value of ['P-256', '', 'auto']) {
  tls.DEFAULT_ECDH_CURVE = value;
  assert.strictEqual(tls.DEFAULT_ECDH_CURVE, value);
  tls.createSecureContext();
}

tls.DEFAULT_ECDH_CURVE = 'not-a-curve';
assert.throws(() => tls.createSecureContext(), {
  code: 'ERR_CRYPTO_OPERATION_FAILED',
  message: 'Failed to set ECDH curve',
});
tls.createSecureContext({ ecdhCurve: 'P-256' });

tls.DEFAULT_ECDH_CURVE = 42;
assert.throws(() => tls.createSecureContext(), {
  code: 'ERR_INVALID_ARG_TYPE',
  message: /tls\.DEFAULT_ECDH_CURVE/,
});
