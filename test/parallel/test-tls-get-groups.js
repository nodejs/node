'use strict';
const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const { hasOpenSSL, isBoringSSL } = require('../common/crypto');
const tls = require('tls');

if (isBoringSSL || !hasOpenSSL(3, 5)) {
  assert.throws(() => tls.getGroups(), {
    code: 'ERR_CRYPTO_UNSUPPORTED_OPERATION',
  });
  return;
}

const groups = tls.getGroups();
assert(Array.isArray(groups));
assert(groups.length > 0);
assert(groups.includes('secp256r1'));
assert(groups.includes('MLKEM768'));

// Each group is accepted by the ecdhCurve option.
for (const group of groups) {
  tls.createSecureContext({ ecdhCurve: group });
}

// The returned array is a copy.
groups.length = 0;
assert.notStrictEqual(tls.getGroups().length, 0);
