'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

// The first bytes of the input decide whether it is read as DER or as PEM.

const assert = require('assert');
const { X509Certificate } = require('crypto');
const { isBoringSSL } = require('../common/crypto');
const fixtures = require('../common/fixtures');

const outer = new X509Certificate(fixtures.readKey('agent1-cert.pem'));
const innerPem = fixtures.readKey('agent2-cert.pem', 'utf8');
const inner = new X509Certificate(innerPem);
const notACertificate = { code: 'ERR_OSSL_PEM_NO_START_LINE' };

function encode(tag, ...parts) {
  const value = Buffer.concat(parts);
  return Buffer.concat([
    Buffer.of(tag, 0x82, value.length >> 8, value.length & 0xff),
    value,
  ]);
}

// Swap the 261 byte BIT STRING of the RSA-2048 signature for PEM text.
const fields = Buffer.concat([
  outer.raw.subarray(4, -261),
  encode(0x03, Buffer.from(`\0\n${innerPem}`)),
]);
const der = encode(0x30, fields);

// Every length fits the short form here, so the leading bytes are printable.
const shortDer = Buffer.from(
  '3066305a020101300506032b65703000301e170d3235303130323033303430355a170d33' +
  '30303130323033303430355a3000302a300506032b65700321002b5c08a2eaa7ba2034e1' +
  'bdd6acc6bec4a20a2297c77ad35946fde1f5f05fefaf300506032b6570030100',
  'hex',
);

// A certificate that carries PEM text is parsed as itself.
for (const raw of [der, shortDer]) {
  for (const trailer of ['', '\n', fixtures.readKey('agent2-key.pem')]) {
    const input = Buffer.concat([raw, Buffer.from(trailer)]);
    assert.deepStrictEqual(new X509Certificate(input).raw, raw);
  }
}

// The BER header forms that OpenSSL decodes are binary as well.
if (!isBoringSSL) {
  for (const input of [
    Buffer.concat([Buffer.of(0x30, 0x80), fields, Buffer.of(0, 0)]),
    Buffer.concat([Buffer.of(0x30, 0x83, 0), der.subarray(2)]),
    Buffer.concat([Buffer.of(0x3f, 0x10), der.subarray(1)]),
    Buffer.concat([Buffer.of(0x3f, 0x80, 0x10), der.subarray(1)]),
  ]) {
    assert.deepStrictEqual(new X509Certificate(input).raw, der);
  }
}

// DER that fails to decode is an error, the PEM text in it is not tried.
for (const input of [
  der.subarray(0, -1),
  encode(0x30, outer.raw.subarray(4), encode(0x04, Buffer.from(`\n${innerPem}`))),
]) {
  assert.throws(() => new X509Certificate(input), notACertificate);
}

// A PEM certificate behind a DER certificate makes the input ambiguous.
for (const raw of [outer.raw, shortDer]) {
  const input = Buffer.concat([raw, Buffer.from(`\n${innerPem}`)]);
  assert.throws(() => new X509Certificate(input), notACertificate);
}

// Text around a PEM certificate is ignored, whatever character it starts with.
for (const text of ['subject=CN = agent2', '0 s:CN = agent2', '0\u00e9', '?']) {
  const cert = new X509Certificate(`${text}\n${innerPem}\x02`);
  assert.deepStrictEqual(cert.raw, inner.raw);
}
