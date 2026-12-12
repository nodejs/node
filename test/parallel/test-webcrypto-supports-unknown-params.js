'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const { supports } = SubtleCrypto;

const digest = { name: 'SHA-256' };
assert.strictEqual(supports('digest', digest), true);
assert.strictEqual(supports('digest', { ...digest, futureParameter: true }), false);
assert.strictEqual(supports('digest', { ...digest, futureParameter: undefined }), false);
assert.strictEqual(supports('digest', Object.defineProperty({ ...digest }, 'futureParameter', {
  value: true,
})), false);

// Only own properties with string keys are checked for unknown parameters.
assert.strictEqual(supports('digest', { ...digest, [Symbol()]: true }), true);
assert.strictEqual(supports('digest', {
  __proto__: { futureParameter: true },
  ...digest,
}), true);

assert.strictEqual(supports('generateKey', {
  name: 'HMAC', hash: { ...digest, futureParameter: true },
}), false);

// Known optional members remain valid when absent from the normalized dictionary.
assert.strictEqual(supports('generateKey', {
  name: 'HMAC', hash: 'SHA-256', length: undefined,
}), true);
assert.strictEqual(supports('importKey', { name: 'AES-GCM', length: 128 }), false);

// getPublicKey checks parameters using the exportKey dictionary.
assert.strictEqual(supports('getPublicKey', { name: 'RSA-PSS' }), true);
assert.strictEqual(supports('getPublicKey', { name: 'RSA-PSS', futureParameter: true }), false);

const aes = { name: 'AES-GCM', iv: new Uint8Array(12) };
const hkdf = {
  name: 'HKDF', hash: 'SHA-256', salt: new Uint8Array(), info: new Uint8Array(),
};
const cases = [
  // AES length belongs to the get key length dictionary, not importKey.
  ['deriveKey', hkdf, { name: 'AES-GCM', length: 128 }],
  // AES-GCM uses the encrypt/decrypt fallback for wrapKey/unwrapKey.
  ['wrapKey', aes, { name: 'AES-GCM' }],
  ['unwrapKey', aes, { name: 'AES-GCM' }],
];
if (supports('encapsulateBits', 'ML-KEM-768')) {
  for (const operation of ['encapsulateKey', 'decapsulateKey']) {
    cases.push([operation, { name: 'ML-KEM-768' }, { name: 'AES-GCM' }]);
  }
}
for (const [operation, algorithm, additional] of cases) {
  assert.strictEqual(supports(operation, algorithm, additional), true);
  assert.strictEqual(supports(operation, { ...algorithm, futureParameter: true }, additional), false);
  assert.strictEqual(supports(operation, algorithm, { ...additional, futureParameter: true }), false);
}
