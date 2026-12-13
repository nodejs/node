'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const { hpke } = require('crypto');
const fixtures = require('../common/fixtures');

const vectorFiles = [
  'draft-ietf-hpke-hpke-06.json',
  'draft-ietf-hpke-pq-05.json',
];

const dhkemIds = new Set([0x0010, 0x0011, 0x0012, 0x0020, 0x0021]);

const hex = (value) => Buffer.from(value, 'hex');

for (const file of vectorFiles) {
  const vectors = JSON.parse(fixtures.readSync(['crypto', 'hpke', file]));
  assert(vectors.length > 0);

  for (const vector of vectors) {
    const suite = {
      kem: vector.kem_id,
      kdf: vector.kdf_id,
      aead: vector.aead_id,
    };
    if (!hpke.isSupported(suite)) {
      common.printSkipMessage(`Unsupported HPKE suite ${JSON.stringify(suite)}`);
      continue;
    }

    // DeriveKeyPair(ikmR) yields the recipient's key pair.
    const { privateKey, publicKey } =
      hpke.deriveKeyPair(vector.kem_id, hex(vector.ikmR));
    assert.strictEqual(
      publicKey.export({ format: 'raw-public' }).toString('hex'),
      vector.pkRm);
    // DHKEM private keys serialize to the scalar, while ML-KEM and hybrid
    // private keys serialize to their seed.
    const privateFormat =
      dhkemIds.has(vector.kem_id) ? 'raw-private' : 'raw-seed';
    assert.strictEqual(
      privateKey.export({ format: privateFormat }).toString('hex'),
      vector.skRm);

    const options = { info: hex(vector.info) };
    if (vector.mode === 1) {
      options.psk = hex(vector.psk);
      options.pskId = hex(vector.psk_id);
    } else {
      assert.strictEqual(vector.mode, 0);
    }

    const recipient =
      hpke.createRecipient(suite, privateKey, hex(vector.enc), options);
    for (const { aad, ct, pt } of vector.encryptions) {
      assert.strictEqual(recipient.open(hex(ct), hex(aad)).toString('hex'), pt);
    }
    for (const { exporter_context, L, exported_value } of vector.exports) {
      assert.strictEqual(
        recipient.export(hex(exporter_context), L).toString('hex'),
        exported_value);
    }

    // The first encryption can also be opened with the single-shot API.
    if (vector.encryptions.length > 0) {
      const [{ aad, ct, pt }] = vector.encryptions;
      const plaintext = hpke.open(suite, privateKey, hex(vector.enc), hex(ct),
                                  { ...options, aad: hex(aad) });
      assert.strictEqual(plaintext.toString('hex'), pt);
    }
  }
}
