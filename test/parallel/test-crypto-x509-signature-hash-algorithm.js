'use strict';

const common = require('../common');

if (!common.hasCrypto)
  common.skip('missing crypto');

const fixtures = require('../common/fixtures');
const assert = require('node:assert/strict');
const { X509Certificate } = require('node:crypto');

// Verify that the signature digest is correctly identified,
// including parameterized signature algorithms such as RSA-PSS.

const testCases = [
  ['rsa-pss-sha1', 'sha1'],
  ['rsa-sha256', 'sha256'],
  ['rsa-pss-sha256', 'sha256'],
  ['rsa-pss-sha384', 'sha384'],
  ['rsa-pss-sha256-mgf1-sha384', 'sha256'],
  ['ed25519', undefined],
];

for (const [name, expected] of testCases) {
  const cert = new X509Certificate(
    fixtures.readKey(`x509-signature-hash/${name}.pem`)
  );

  assert.strictEqual(
    cert.signatureHashAlgorithm,
    expected,
    name
  );

  // Verify that repeated access returns the same value.
  assert.strictEqual(
    cert.signatureHashAlgorithm,
    expected,
    `${name}: cached value`
  );
}

// Invalid RSA-PSS parameters must not produce a signature digest.
{
  const original = new X509Certificate(
    fixtures.readKey('x509-signature-hash/rsa-pss-sha256.pem')
  ).raw;

  const invalidParameters = [
    // Negative salt length.
    ['a203020120', 'a2030201ff'],

    // Invalid trailer field.
    ['a203020120', 'a303020102'],

    // Invalid mask generation algorithm.
    ['06092a864886f70d010108', '06092a864886f70d010109'],
  ];

  for (const [from, to] of invalidParameters) {
    const der = Buffer.from(original);
    const source = Buffer.from(from, 'hex');
    const target = Buffer.from(to, 'hex');

    assert.strictEqual(source.length, target.length);

    let offset = 0;
    let count = 0;

    // Replace both the inner and outer signature algorithm parameters.
    while ((offset = der.indexOf(source, offset)) !== -1) {
      target.copy(der, offset);
      offset += source.length;
      count++;
    }

    assert.strictEqual(count, 2);

    const cert = new X509Certificate(der);
    assert.strictEqual(cert.signatureHashAlgorithm, undefined);
    assert.strictEqual(cert.signatureHashAlgorithm, undefined);
  }
}
