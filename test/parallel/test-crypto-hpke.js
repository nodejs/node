'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const {
  createPublicKey,
  createSecretKey,
  generateKeyPairSync,
  hpke,
  randomBytes,
} = require('crypto');

common.expectWarning('ExperimentalWarning',
                     'crypto.hpke is an experimental feature and might ' +
                     'change at any time');

const kems = [
  'P-256', 'P-384', 'P-521', 'X25519', 'X448',
  'ML-KEM-512', 'ML-KEM-768', 'ML-KEM-1024',
  'MLKEM768-P256', 'MLKEM1024-P384', 'MLKEM768-X25519',
];
const kdfs = [
  'HKDF-SHA256', 'HKDF-SHA384', 'HKDF-SHA512',
  'SHAKE128', 'SHAKE256', 'TurboSHAKE128', 'TurboSHAKE256',
];
const aeads = ['AES-128-GCM', 'AES-256-GCM', 'ChaCha20-Poly1305'];

// Nsk for each KEM, which is the minimum DeriveKeyPair() input length.
const privateKeyLengths = {
  'P-256': 32, 'P-384': 48, 'P-521': 66, 'X25519': 32, 'X448': 56,
  'ML-KEM-512': 64, 'ML-KEM-768': 64, 'ML-KEM-1024': 64,
  'MLKEM768-P256': 32, 'MLKEM1024-P384': 32, 'MLKEM768-X25519': 32,
};

const supportedKems = kems.filter((kem) => hpke.isSupported(
  { kem, kdf: 'HKDF-SHA256', aead: 'AES-128-GCM' }));
assert(supportedKems.includes('P-256'));
assert(supportedKems.includes('P-384'));

function keyPair(kem) {
  return hpke.deriveKeyPair(kem, randomBytes(privateKeyLengths[kem]));
}

// X25519 is not available with the FIPS provider. P-384 (rather than P-256)
// keeps the P-256 cases below distinct from the base suite.
const baseKem = supportedKems.includes('X25519') ? 'X25519' : 'P-384';
const baseSuite = { kem: baseKem, kdf: 'HKDF-SHA256', aead: 'AES-128-GCM' };
const baseKeys = keyPair(baseKem);
// Nenc of the base KEM.
const baseEncLength = { 'X25519': 32, 'P-384': 97 }[baseKem];

// Round trips for every supported suite, using both the context API and the
// single-shot API.
let suiteCount = 0;
for (const kem of supportedKems) {
  const { publicKey, privateKey } = keyPair(kem);
  for (const kdf of kdfs) {
    for (const aead of aeads) {
      const suite = { kem, kdf, aead };
      if (!hpke.isSupported(suite)) continue;
      const info = Buffer.from(`info ${kem} ${kdf} ${aead}`);

      suiteCount++;
      const sender = hpke.createSender(suite, publicKey, { info });
      const recipient =
        hpke.createRecipient(suite, privateKey, sender.enc, { info });
      for (let i = 0; i < 3; i++) {
        const plaintext = Buffer.from(`message ${i}`);
        const aad = Buffer.from(`aad ${i}`);
        const ciphertext = sender.seal(plaintext, aad);
        assert.strictEqual(ciphertext.length, plaintext.length + 16);
        assert.deepStrictEqual(recipient.open(ciphertext, aad), plaintext);
      }
      assert.deepStrictEqual(sender.export('context', 42),
                             recipient.export('context', 42));

      const plaintext = Buffer.from('single-shot');
      const { enc, ciphertext } =
        hpke.seal(suite, publicKey, plaintext, { info });
      assert.deepStrictEqual(
        hpke.open(suite, privateKey, enc, ciphertext, { info }), plaintext);
    }
  }
}

assert(suiteCount >= supportedKems.length * kdfs.length * aeads.length / 2);

// Numeric identifiers are accepted.
{
  const kem = { 'X25519': 0x0020, 'P-384': 0x0011 }[baseKem];
  const suite = { kem, kdf: 0x0001, aead: 0x0001 };
  assert.strictEqual(hpke.isSupported(suite), true);
  const { enc, ciphertext } =
    hpke.seal(suite, baseKeys.publicKey, Buffer.from('hello'));
  assert.deepStrictEqual(
    hpke.open(baseSuite, baseKeys.privateKey, enc, ciphertext),
    Buffer.from('hello'));
}

// Unknown identifiers make isSupported() return false, and the other
// functions throw.
for (const [suite, name] of [
  [{ ...baseSuite, kem: 'P-192' }, 'suite.kem'],
  [{ ...baseSuite, kem: 0x0013 }, 'suite.kem'],
  [{ ...baseSuite, kem: 'x25519' }, 'suite.kem'],
  [{ ...baseSuite, kdf: 'SHA256' }, 'suite.kdf'],
  [{ ...baseSuite, kdf: undefined }, 'suite.kdf'],
  [{ ...baseSuite, aead: 'AES-192-GCM' }, 'suite.aead'],
  [{ ...baseSuite, aead: 1.5 }, 'suite.aead'],
]) {
  assert.strictEqual(hpke.isSupported(suite), false);
  const expected = {
    code: 'ERR_INVALID_ARG_VALUE',
    message: new RegExp(`^The property '${name.replaceAll('.', '\\.')}' `),
  };
  assert.throws(() => hpke.createSender(suite, baseKeys.publicKey), expected);
  if (name !== 'suite.aead') {
    assert.throws(() => hpke.seal(suite, baseKeys.publicKey, 'x'), expected);
  }
}
for (const suite of [undefined, null, 'X25519', 1]) {
  assert.throws(() => hpke.isSupported(suite),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => hpke.createSender(suite, baseKeys.publicKey),
                { code: 'ERR_INVALID_ARG_TYPE' });
}

// Messages must be opened in order. A failed open does not advance the
// sequence number.
{
  const sender = hpke.createSender(baseSuite, baseKeys.publicKey);
  const recipient =
    hpke.createRecipient(baseSuite, baseKeys.privateKey, sender.enc);
  const first = sender.seal(Buffer.from('first'));
  const second = sender.seal(Buffer.from('second'));
  assert.throws(() => recipient.open(second), {
    code: 'ERR_CRYPTO_OPERATION_FAILED',
    message: 'HPKE open failed',
  });
  assert.deepStrictEqual(recipient.open(first), Buffer.from('first'));
  assert.deepStrictEqual(recipient.open(second), Buffer.from('second'));
  // Reopening a message fails.
  assert.throws(() => recipient.open(second),
                { code: 'ERR_CRYPTO_OPERATION_FAILED' });
}

// Tampering with the ciphertext, the aad, the info or the enc is detected.
{
  const plaintext = Buffer.from('attack at dawn');
  const aad = Buffer.from('header');
  const info = Buffer.from('application');
  const { enc, ciphertext } = hpke.seal(
    baseSuite, baseKeys.publicKey, plaintext, { info, aad });
  const open = (overrides = {}) => hpke.open(
    baseSuite, baseKeys.privateKey, overrides.enc ?? enc,
    overrides.ciphertext ?? ciphertext,
    { info: overrides.info ?? info, aad: overrides.aad ?? aad });
  assert.deepStrictEqual(open(), plaintext);

  const tampered = Buffer.from(ciphertext);
  tampered[0] ^= 1;
  const tamperedEnc = Buffer.from(enc);
  tamperedEnc[0] ^= 1;
  for (const overrides of [
    { ciphertext: tampered },
    { ciphertext: ciphertext.subarray(0, ciphertext.length - 1) },
    { ciphertext: ciphertext.subarray(0, 15) },
    { aad: Buffer.from('Header') },
    { info: Buffer.from('Application') },
  ]) {
    assert.throws(() => open(overrides), {
      code: 'ERR_CRYPTO_OPERATION_FAILED',
      message: 'HPKE open failed',
    });
  }
  // Every X25519 public key is valid, so a modified X25519 enc only fails to
  // decrypt. A modified NIST curve enc is not an uncompressed point.
  assert.throws(() => open({ enc: tamperedEnc }), {
    code: 'ERR_CRYPTO_OPERATION_FAILED',
    message: baseKem === 'X25519' ?
      'HPKE open failed' : 'HPKE decapsulation failed',
  });

  // The encapsulated key must have the right length.
  assert.throws(() => open({ enc: enc.subarray(1) }), {
    code: 'ERR_CRYPTO_OPERATION_FAILED',
    message: 'HPKE decapsulation failed',
  });
  assert.throws(
    () => hpke.createRecipient(baseSuite, baseKeys.privateKey, enc.subarray(1)),
    { code: 'ERR_CRYPTO_OPERATION_FAILED',
      message: 'HPKE decapsulation failed' });
}

// Invalid encapsulated keys and recipient public keys are rejected.
{
  const decapFailed = {
    code: 'ERR_CRYPTO_OPERATION_FAILED',
    message: 'HPKE decapsulation failed',
  };
  const encapFailed = {
    code: 'ERR_CRYPTO_OPERATION_FAILED',
    message: 'HPKE encapsulation failed',
  };

  // A NIST curve enc must be an uncompressed point on the curve.
  const p256Suite = { ...baseSuite, kem: 'P-256' };
  const p256 = keyPair('P-256');
  const { enc } = hpke.seal(p256Suite, p256.publicKey, 'x');
  const compressed = Buffer.from(enc);
  compressed[0] = 0x02;
  const offCurve = Buffer.from(enc);
  offCurve[64] ^= 1;
  for (const bad of [compressed, offCurve]) {
    assert.throws(() => hpke.createRecipient(p256Suite, p256.privateKey, bad),
                  decapFailed);
  }

  if (supportedKems.includes('X25519')) {
    // An all-zero X25519 shared secret is rejected, both when decapsulating a
    // low-order enc and when encapsulating to a low-order public key.
    const x25519Suite = { ...baseSuite, kem: 'X25519' };
    const x25519 = keyPair('X25519');
    assert.throws(
      () => hpke.createRecipient(x25519Suite, x25519.privateKey,
                                 Buffer.alloc(32)),
      decapFailed);
    const lowOrder = createPublicKey({
      key: Buffer.alloc(32),
      format: 'raw-public',
      asymmetricKeyType: 'x25519',
    });
    assert.throws(() => hpke.createSender(x25519Suite, lowOrder), encapFailed);
    assert.throws(() => hpke.seal(x25519Suite, lowOrder, 'x'), encapFailed);
    hpke.seal(x25519Suite, lowOrder, 'x', common.mustCall((err, result) => {
      assert.strictEqual(err.code, encapFailed.code);
      assert.strictEqual(err.message, encapFailed.message);
      assert.strictEqual(result, undefined);
    }));
  }

  if (supportedKems.includes('MLKEM768-X25519')) {
    // The same applies to the X25519 component of a hybrid public key.
    const raw = generateKeyPairSync('mlkem768-x25519').publicKey
      .export({ format: 'raw-public' });
    raw.fill(0, raw.length - 32);
    const lowOrder = createPublicKey({
      key: raw,
      format: 'raw-public',
      asymmetricKeyType: 'mlkem768-x25519',
    });
    assert.throws(
      () => hpke.createSender({ ...baseSuite, kem: 'MLKEM768-X25519' },
                              lowOrder),
      encapFailed);
  }
}

// Empty plaintext and aad.
{
  const sender = hpke.createSender(baseSuite, baseKeys.publicKey);
  const recipient =
    hpke.createRecipient(baseSuite, baseKeys.privateKey, sender.enc);
  const ciphertext = sender.seal(Buffer.alloc(0));
  assert.strictEqual(ciphertext.length, 16);
  assert.deepStrictEqual(recipient.open(ciphertext), Buffer.alloc(0));
  assert.deepStrictEqual(recipient.open(sender.seal('text', '')),
                         Buffer.from('text'));
}

// The enc getter returns a copy.
{
  const sender = hpke.createSender(baseSuite, baseKeys.publicKey);
  const enc = sender.enc;
  assert.strictEqual(enc.length, baseEncLength);
  enc.fill(0);
  assert.notDeepStrictEqual(sender.enc, enc);
}

// PSK mode.
{
  const psk = randomBytes(32);
  const pskId = Buffer.from('psk id');
  const sender =
    hpke.createSender(baseSuite, baseKeys.publicKey, { psk, pskId });
  const recipient = hpke.createRecipient(
    baseSuite, baseKeys.privateKey, sender.enc, { psk, pskId });
  assert.deepStrictEqual(recipient.open(sender.seal('secret')),
                         Buffer.from('secret'));

  // The recipient must use the same PSK, the same PSK ID and the same mode.
  for (const options of [
    {},
    { psk: randomBytes(32), pskId },
    { psk, pskId: Buffer.from('other id') },
  ]) {
    const { enc, ciphertext } =
      hpke.seal(baseSuite, baseKeys.publicKey, 'secret', { psk, pskId });
    assert.throws(
      () => hpke.open(baseSuite, baseKeys.privateKey, enc, ciphertext, options),
      { code: 'ERR_CRYPTO_OPERATION_FAILED' });
  }

  assert.throws(
    () => hpke.createSender(baseSuite, baseKeys.publicKey, { psk }), {
      code: 'ERR_INVALID_ARG_VALUE',
      message: 'The psk and pskId options must be provided together',
    });
  assert.throws(
    () => hpke.seal(baseSuite, baseKeys.publicKey, 'x', { pskId }), {
      code: 'ERR_INVALID_ARG_VALUE',
      message: 'The psk and pskId options must be provided together',
    });
  assert.throws(
    () => hpke.createSender(baseSuite, baseKeys.publicKey,
                            { psk: randomBytes(31), pskId }), {
      code: 'ERR_INVALID_ARG_VALUE',
      message: 'The psk must be at least 32 bytes',
    });
}

// Length limits on the key schedule inputs.
{
  const long = Buffer.alloc(65536);
  for (const options of [
    { info: long },
    { psk: long, pskId: 'id' },
    { psk: randomBytes(32), pskId: long },
  ]) {
    assert.throws(
      () => hpke.createSender(baseSuite, baseKeys.publicKey, options),
      { code: 'ERR_OUT_OF_RANGE' });
  }
  const sender = hpke.createSender(baseSuite, baseKeys.publicKey,
                                   { info: long.subarray(1) });
  assert.strictEqual(sender.enc.length, baseEncLength);
}

// Export lengths are limited to 255 * Nh for HKDF and 65535 for the one-stage
// KDFs.
{
  const sender = hpke.createSender(baseSuite, baseKeys.publicKey);
  assert.strictEqual(sender.export('', 255 * 32).length, 255 * 32);
  assert.throws(() => sender.export('', 255 * 32 + 1), {
    code: 'ERR_OUT_OF_RANGE',
    message: 'The length must be between 1 and 8160 for this cipher suite',
  });
  for (const length of [0, -1, 1.5, '32', 2 ** 32]) {
    assert.throws(() => sender.export('', length),
                  { code: /^ERR_OUT_OF_RANGE$|^ERR_INVALID_ARG_TYPE$/ });
  }
  assert.throws(() => sender.export(1, 32), { code: 'ERR_INVALID_ARG_TYPE' });

  const shakeSuite = { ...baseSuite, kdf: 'SHAKE256' };
  if (hpke.isSupported(shakeSuite)) {
    const shakeSender = hpke.createSender(shakeSuite, baseKeys.publicKey);
    assert.strictEqual(shakeSender.export('', 65535).length, 65535);
    assert.throws(() => shakeSender.export('', 65536),
                  { code: 'ERR_OUT_OF_RANGE' });
  }
}

// The export-only AEAD.
{
  const suite = { ...baseSuite, aead: 'export-only' };
  const sender = hpke.createSender(suite, baseKeys.publicKey);
  const recipient =
    hpke.createRecipient(suite, baseKeys.privateKey, sender.enc);
  assert.deepStrictEqual(sender.export('ctx', 64), recipient.export('ctx', 64));
  assert.notDeepStrictEqual(sender.export('ctx', 64),
                            sender.export('ctx2', 64));
  assert.throws(() => sender.seal('x'), { code: 'ERR_CRYPTO_INVALID_STATE' });
  assert.throws(() => recipient.open(Buffer.alloc(16)),
                { code: 'ERR_CRYPTO_INVALID_STATE' });
  assert.throws(() => hpke.seal(suite, baseKeys.publicKey, 'x'),
                { code: 'ERR_INVALID_ARG_VALUE' });
  assert.throws(
    () => hpke.open(suite, baseKeys.privateKey, sender.enc, Buffer.alloc(16)),
    { code: 'ERR_INVALID_ARG_VALUE' });
}

// Keys must match the KEM.
{
  const p256 = keyPair('P-256');
  const p384 = keyPair('P-384');
  const mismatches = [
    [{ ...baseSuite, kem: 'P-256' }, baseKeys],
    [{ ...baseSuite, kem: 'P-256' }, p384],
    [{ ...baseSuite, kem: 'P-384' }, p256],
    [baseSuite, p256],
  ];
  if (supportedKems.includes('X448')) {
    mismatches.push([baseSuite, keyPair('X448')]);
  }
  // BoringSSL does not support ML-KEM-512.
  if (supportedKems.includes('ML-KEM-512')) {
    mismatches.push(
      [{ ...baseSuite, kem: 'ML-KEM-768' }, keyPair('ML-KEM-512')]);
  }
  if (supportedKems.includes('MLKEM768-X25519')) {
    const mlkem768 = keyPair('ML-KEM-768');
    const hybrid = keyPair('MLKEM768-X25519');
    mismatches.push(
      [{ ...baseSuite, kem: 'ML-KEM-768' }, hybrid],
      [{ ...baseSuite, kem: 'MLKEM768-X25519' }, mlkem768],
      [{ ...baseSuite, kem: 'MLKEM768-P256' }, hybrid],
      [{ ...baseSuite, kem: 'MLKEM768-X25519' }, baseKeys],
      [baseSuite, hybrid],
    );
  }
  const rsa = generateKeyPairSync('rsa', { modulusLength: 2048 });
  const ed25519 = generateKeyPairSync('ed25519');
  mismatches.push([baseSuite, rsa], [baseSuite, ed25519]);

  const expected = {
    code: 'ERR_CRYPTO_INVALID_KEYTYPE',
    message: 'The key is not compatible with the HPKE KEM',
  };
  for (const [suite, { publicKey, privateKey }] of mismatches) {
    assert.throws(() => hpke.createSender(suite, publicKey), expected);
    assert.throws(() => hpke.seal(suite, publicKey, 'x'), expected);
    const enc = Buffer.alloc(32);
    assert.throws(() => hpke.createRecipient(suite, privateKey, enc), expected);
    assert.throws(() => hpke.open(suite, privateKey, enc, 'x'), expected);
  }

  // The recipient key must be a private key.
  assert.throws(
    () => hpke.createRecipient(baseSuite, baseKeys.publicKey, Buffer.alloc(32)),
    { code: 'ERR_CRYPTO_INVALID_KEY_OBJECT_TYPE' });
  assert.throws(
    () => hpke.createSender(baseSuite, createSecretKey(Buffer.alloc(32))),
    { code: 'ERR_CRYPTO_INVALID_KEY_OBJECT_TYPE' });
}

// The sender accepts private keys, and keys in any supported encoding.
{
  const { publicKey, privateKey } = generateKeyPairSync('ec', {
    namedCurve: 'P-256',
  });
  const suite = { ...baseSuite, kem: 'P-256' };
  for (const senderKey of [
    publicKey,
    privateKey,
    publicKey.export({ format: 'pem', type: 'spki' }),
    { key: publicKey.export({ format: 'jwk' }), format: 'jwk' },
  ]) {
    const { enc, ciphertext } = hpke.seal(suite, senderKey, 'hello');
    for (const recipientKey of [
      privateKey,
      privateKey.export({ format: 'pem', type: 'pkcs8' }),
    ]) {
      assert.deepStrictEqual(
        hpke.open(suite, recipientKey, enc, ciphertext), Buffer.from('hello'));
    }
  }
}

// Keys from generateKeyPair() work with the matching KEMs.
for (const [kem, type, options] of [
  ['P-384', 'ec', { namedCurve: 'P-384' }],
  ['X25519', 'x25519'],
  ['X448', 'x448'],
  ['ML-KEM-768', 'ml-kem-768'],
  ['MLKEM768-X25519', 'mlkem768-x25519'],
  ['MLKEM1024-P384', 'mlkem1024-p384'],
]) {
  if (!supportedKems.includes(kem)) continue;
  const { publicKey, privateKey } = generateKeyPairSync(type, options);
  const suite = { ...baseSuite, kem };
  const { enc, ciphertext } = hpke.seal(suite, publicKey, 'generated');
  assert.deepStrictEqual(hpke.open(suite, privateKey, enc, ciphertext),
                         Buffer.from('generated'));
}

// deriveKeyPair() is deterministic and requires at least Nsk bytes of input.
for (const kem of supportedKems) {
  const ikm = randomBytes(privateKeyLengths[kem]);
  const a = hpke.deriveKeyPair(kem, ikm);
  const b = hpke.deriveKeyPair(kem, ikm);
  assert.strictEqual(a.privateKey.type, 'private');
  assert.strictEqual(a.publicKey.type, 'public');
  assert(a.privateKey.equals(b.privateKey));
  assert(a.publicKey.equals(b.publicKey));
  assert(!a.publicKey.equals(keyPair(kem).publicKey));
  assert.throws(() => hpke.deriveKeyPair(kem, ikm.subarray(1)), {
    code: 'ERR_OUT_OF_RANGE',
    message: `The ikm must be at least ${ikm.length} bytes for this KEM`,
  });
}
assert.throws(() => hpke.deriveKeyPair('P-192', randomBytes(32)),
              { code: 'ERR_INVALID_ARG_VALUE' });
assert.throws(() => hpke.deriveKeyPair('X25519', 32),
              { code: 'ERR_INVALID_ARG_TYPE' });

// The context classes cannot be constructed directly.
{
  const sender = hpke.createSender(baseSuite, baseKeys.publicKey);
  const recipient =
    hpke.createRecipient(baseSuite, baseKeys.privateKey, sender.enc);
  assert.throws(() => new sender.constructor(),
                { code: 'ERR_ILLEGAL_CONSTRUCTOR' });
  assert.throws(() => new recipient.constructor(),
                { code: 'ERR_ILLEGAL_CONSTRUCTOR' });
}

// Argument validation.
{
  const { publicKey, privateKey } = baseKeys;
  assert.throws(() => hpke.seal(baseSuite, publicKey, 1),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => hpke.seal(baseSuite, publicKey, 'x', 'options'),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => hpke.seal(baseSuite, publicKey, 'x', {}, 'callback'),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => hpke.seal(baseSuite, publicKey, 'x', { aad: 1 }),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => hpke.seal(baseSuite, publicKey, 'x', { info: 1 }),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => hpke.open(baseSuite, privateKey, 1, 'x'),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => hpke.createRecipient(baseSuite, privateKey),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => hpke.createSender(baseSuite, publicKey, null),
                { code: 'ERR_INVALID_ARG_TYPE' });

  // Key errors name the key parameter.
  assert.throws(() => hpke.seal(baseSuite, 1, 'x'), {
    code: 'ERR_INVALID_ARG_TYPE',
    message: /^The "publicKey" argument /,
  });
  assert.throws(() => hpke.createSender(baseSuite, 1), {
    code: 'ERR_INVALID_ARG_TYPE',
    message: /^The "publicKey" argument /,
  });
  assert.throws(() => hpke.open(baseSuite, 1, Buffer.alloc(32), 'x'), {
    code: 'ERR_INVALID_ARG_TYPE',
    message: /^The "privateKey" argument /,
  });
  assert.throws(() => hpke.createRecipient(baseSuite, 1, Buffer.alloc(32)), {
    code: 'ERR_INVALID_ARG_TYPE',
    message: /^The "privateKey" argument /,
  });
}

// The single-shot functions accept a callback.
{
  const { publicKey, privateKey } = baseKeys;
  const plaintext = Buffer.from('async');
  const aad = Buffer.from('aad');
  hpke.seal(baseSuite, publicKey, plaintext, { aad },
            common.mustSucceed(({ enc, ciphertext }) => {
              assert.strictEqual(enc.length, baseEncLength);
              hpke.open(baseSuite, privateKey, enc, ciphertext, { aad },
                        common.mustSucceed((result) => {
                          assert.deepStrictEqual(result, plaintext);
                        }));
              hpke.open(baseSuite, privateKey, enc, ciphertext,
                        common.mustCall((err, result) => {
                          assert.strictEqual(err.code,
                                             'ERR_CRYPTO_OPERATION_FAILED');
                          assert.strictEqual(err.message, 'HPKE open failed');
                          assert.strictEqual(result, undefined);
                        }));
            }));

  // The options argument is optional.
  hpke.seal(baseSuite, publicKey, plaintext,
            common.mustSucceed(({ enc, ciphertext }) => {
              hpke.open(baseSuite, privateKey, enc, ciphertext,
                        common.mustSucceed((result) => {
                          assert.deepStrictEqual(result, plaintext);
                        }));
            }));

  // Inputs are copied before the job starts.
  const mutable = Buffer.from('mutable');
  hpke.seal(baseSuite, publicKey, mutable,
            common.mustSucceed(({ enc, ciphertext }) => {
              assert.deepStrictEqual(
                hpke.open(baseSuite, privateKey, enc, ciphertext),
                Buffer.from('mutable'));
            }));
  mutable.fill(0);
}
