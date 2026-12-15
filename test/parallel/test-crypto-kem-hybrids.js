'use strict';

// Tests the hybrid KEMs (MLKEM768-P256, MLKEM768-X25519, MLKEM1024-P384)
// through the KeyObject API. Known-answer tests for the algorithms themselves
// live in test-webcrypto-kem-hybrids.js and test-crypto-hpke-vectors.js.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const { hasFIPS, hasOpenSSL, isBoringSSL } = require('../common/crypto');

if (!hasOpenSSL(3, 5) && !isBoringSSL)
  common.skip('requires OpenSSL >= 3.5 or BoringSSL');

const assert = require('assert');
const crypto = require('crypto');
const { once } = require('events');
const { MessageChannel } = require('worker_threads');
const fixtures = require('../common/fixtures');
const { promisify } = require('util');

const {
  createPrivateKey,
  createPublicKey,
  decapsulate,
  encapsulate,
  generateKeyPair,
  generateKeyPairSync,
  KeyObject,
} = crypto;
const { subtle } = globalThis.crypto;

const algorithms = [
  {
    type: 'mlkem768-p256',
    name: 'MLKEM768-P256',
    publicKeyLength: 1184 + 65,
    ciphertextLength: 1088 + 65,
    pqCiphertextLength: 1088,
  },
  {
    type: 'mlkem768-x25519',
    name: 'MLKEM768-X25519',
    publicKeyLength: 1184 + 32,
    ciphertextLength: 1088 + 32,
    pqCiphertextLength: 1088,
  },
  {
    type: 'mlkem1024-p384',
    name: 'MLKEM1024-P384',
    publicKeyLength: 1568 + 97,
    ciphertextLength: 1568 + 97,
    pqCiphertextLength: 1568,
  },
];

// The hybrid KEMs are not available in FIPS mode, in node:crypto, HPKE or
// Web Crypto, even where their component algorithms are.
if (hasFIPS()) {
  const unsupported = { code: 'ERR_INVALID_ARG_VALUE' };
  for (const { type, name, publicKeyLength } of algorithms) {
    assert.throws(() => generateKeyPairSync(type), unsupported);
    assert.throws(() => generateKeyPair(type, common.mustNotCall()),
                  unsupported);
    assert.throws(() => createPrivateKey({
      key: Buffer.alloc(32), format: 'raw-seed', asymmetricKeyType: type,
    }), unsupported);
    assert.throws(() => createPublicKey({
      key: Buffer.alloc(publicKeyLength),
      format: 'raw-public',
      asymmetricKeyType: type,
    }), unsupported);
    assert.throws(() => createPublicKey({
      key: { kty: 'AKP', alg: name, pub: 'AA' }, format: 'jwk',
    }), unsupported);
    assert.strictEqual(crypto.hpke.isSupported({
      kem: name, kdf: 'HKDF-SHA256', aead: 'AES-128-GCM',
    }), false);
    assert.strictEqual(subtle.constructor.supports(
      'generateKey', name), false);
  }
  return;
}

const invalidKeyType = {
  code: 'ERR_CRYPTO_INVALID_KEYTYPE',
  message: 'Hybrid KEM keys can only be used for key encapsulation',
};
const incompatibleKeyOptions = { code: 'ERR_CRYPTO_INCOMPATIBLE_KEY_OPTIONS' };

function assertKeyPair({ publicKey, privateKey }, { type, publicKeyLength }) {
  assert(publicKey instanceof KeyObject);
  assert(privateKey instanceof KeyObject);
  assert.strictEqual(publicKey.type, 'public');
  assert.strictEqual(privateKey.type, 'private');
  assert.strictEqual(publicKey.asymmetricKeyType, type);
  assert.strictEqual(privateKey.asymmetricKeyType, type);
  assert.deepStrictEqual(publicKey.asymmetricKeyDetails, {});
  assert.deepStrictEqual(privateKey.asymmetricKeyDetails, {});
  assert.strictEqual(
    publicKey.export({ format: 'raw-public' }).byteLength, publicKeyLength);
  assert.strictEqual(privateKey.export({ format: 'raw-seed' }).byteLength, 32);
}

function assertRoundTrip(publicKey, privateKey, { ciphertextLength }) {
  const { sharedKey, ciphertext } = encapsulate(publicKey);
  assert.strictEqual(sharedKey.byteLength, 32);
  assert.strictEqual(ciphertext.byteLength, ciphertextLength);
  assert.deepStrictEqual(decapsulate(privateKey, ciphertext), sharedKey);
  return { sharedKey, ciphertext };
}

async function testAlgorithm(algorithm) {
  const { type, name, publicKeyLength, pqCiphertextLength } = algorithm;

  // Key generation.
  const keyPair = generateKeyPairSync(type);
  assertKeyPair(keyPair, algorithm);
  const { publicKey, privateKey } = keyPair;
  assertKeyPair(await promisify(generateKeyPair)(type), algorithm);

  // Encapsulation, synchronously and with a callback.
  const { ciphertext } = assertRoundTrip(publicKey, privateKey, algorithm);
  // The private key can also be used to encapsulate.
  assertRoundTrip(privateKey, privateKey, algorithm);
  const encapsulated = await promisify(encapsulate)(publicKey);
  assert.deepStrictEqual(
    await promisify(decapsulate)(privateKey, encapsulated.ciphertext),
    encapsulated.sharedKey);

  // Raw formats.
  const rawPublic = publicKey.export({ format: 'raw-public' });
  const seed = privateKey.export({ format: 'raw-seed' });
  const importedPublic = createPublicKey({
    key: rawPublic, format: 'raw-public', asymmetricKeyType: type,
  });
  const importedPrivate = createPrivateKey({
    key: seed, format: 'raw-seed', asymmetricKeyType: type,
  });
  assert(importedPublic.equals(publicKey));
  assert(importedPrivate.equals(privateKey));
  assert(createPublicKey(privateKey).equals(publicKey));
  assert(createPublicKey(importedPrivate).equals(importedPublic));
  assert.deepStrictEqual(decapsulate(importedPrivate, ciphertext),
                         decapsulate(privateKey, ciphertext));
  assertRoundTrip(importedPublic, importedPrivate, algorithm);

  // A raw-seed import derives the same key pair every time.
  const zeroSeed = Buffer.alloc(32);
  const fromZeroSeed = createPrivateKey({
    key: zeroSeed, format: 'raw-seed', asymmetricKeyType: type,
  });
  assert(fromZeroSeed.equals(createPrivateKey({
    key: zeroSeed, format: 'raw-seed', asymmetricKeyType: type,
  })));
  assert(!fromZeroSeed.equals(privateKey));
  assert(!createPublicKey(fromZeroSeed).equals(publicKey));

  // JWK.
  const publicJwk = publicKey.export({ format: 'jwk' });
  const privateJwk = privateKey.export({ format: 'jwk' });
  assert.deepStrictEqual(publicJwk, {
    kty: 'AKP',
    alg: name,
    pub: rawPublic.toString('base64url'),
  });
  assert.deepStrictEqual(privateJwk, {
    kty: 'AKP',
    alg: name,
    pub: rawPublic.toString('base64url'),
    priv: seed.toString('base64url'),
  });
  assert(createPublicKey({ key: publicJwk, format: 'jwk' }).equals(publicKey));
  assert(createPublicKey({ key: privateJwk, format: 'jwk' }).equals(publicKey));
  assert(createPrivateKey({ key: privateJwk, format: 'jwk' })
    .equals(privateKey));
  assert.throws(() => createPrivateKey({ key: publicJwk, format: 'jwk' }), {
    code: 'ERR_CRYPTO_INVALID_JWK',
  });
  // The public key must match the one derived from the seed.
  const otherPublicKey = generateKeyPairSync(type).publicKey;
  assert.throws(() => createPrivateKey({
    key: { ...privateJwk, pub: otherPublicKey.export({ format: 'jwk' }).pub },
    format: 'jwk',
  }), { code: 'ERR_CRYPTO_INVALID_JWK', message: 'Invalid JWK AKP key' });
  assert.throws(() => createPrivateKey({
    key: { ...privateJwk, priv: Buffer.alloc(31).toString('base64url') },
    format: 'jwk',
  }), { code: 'ERR_CRYPTO_INVALID_JWK', message: 'Invalid JWK AKP key' });
  assert.throws(() => createPublicKey({
    key: { ...publicJwk, pub: Buffer.alloc(publicKeyLength - 1).toString('base64url') },
    format: 'jwk',
  }), { code: 'ERR_CRYPTO_INVALID_JWK', message: 'Invalid JWK AKP key' });
  assert.throws(() => createPublicKey({
    key: { ...publicJwk, pub: 1 },
    format: 'jwk',
  }), { code: 'ERR_CRYPTO_INVALID_JWK', message: 'Invalid JWK AKP key' });

  // Key generation with encodings.
  const encoded = generateKeyPairSync(type, {
    publicKeyEncoding: { format: 'raw-public' },
    privateKeyEncoding: { format: 'raw-seed' },
  });
  assert.strictEqual(encoded.publicKey.byteLength, publicKeyLength);
  assert.strictEqual(encoded.privateKey.byteLength, 32);
  const encodedJwk = generateKeyPairSync(type, {
    publicKeyEncoding: { format: 'jwk' },
    privateKeyEncoding: { format: 'jwk' },
  });
  assert.strictEqual(encodedJwk.publicKey.alg, name);
  assert.strictEqual(encodedJwk.privateKey.alg, name);

  // Hybrid KEM keys have no PEM, DER or raw-private form.
  assert.throws(() => publicKey.export({ format: 'pem', type: 'spki' }),
                incompatibleKeyOptions);
  assert.throws(() => publicKey.export({ format: 'der', type: 'spki' }),
                incompatibleKeyOptions);
  assert.throws(() => privateKey.export({ format: 'pem', type: 'pkcs8' }),
                incompatibleKeyOptions);
  assert.throws(() => privateKey.export({ format: 'raw-private' }),
                incompatibleKeyOptions);
  assert.throws(() => generateKeyPairSync(type, {
    publicKeyEncoding: { format: 'pem', type: 'spki' },
  }), incompatibleKeyOptions);
  assert.throws(() => generateKeyPairSync(type, {
    privateKeyEncoding: { format: 'der', type: 'pkcs8' },
  }), incompatibleKeyOptions);
  assert.throws(() => generateKeyPairSync(type, {
    privateKeyEncoding: { format: 'raw-private' },
  }), incompatibleKeyOptions);
  assert.throws(() => createPrivateKey({
    key: seed, format: 'raw-private', asymmetricKeyType: type,
  }), incompatibleKeyOptions);

  // Invalid raw key material.
  for (const length of [0, 31, 33]) {
    assert.throws(() => createPrivateKey({
      key: Buffer.alloc(length), format: 'raw-seed', asymmetricKeyType: type,
    }), { code: 'ERR_INVALID_ARG_VALUE', message: /Invalid key data/ });
  }
  for (const length of [publicKeyLength - 1, publicKeyLength + 1]) {
    assert.throws(() => createPublicKey({
      key: Buffer.alloc(length), format: 'raw-public', asymmetricKeyType: type,
    }), { code: 'ERR_INVALID_ARG_VALUE', message: /Invalid key data/ });
  }

  // Ciphertexts of the wrong length are rejected.
  for (const length of [0, ciphertext.byteLength - 1, ciphertext.byteLength + 1]) {
    assert.throws(() => decapsulate(privateKey, Buffer.alloc(length)), {
      code: 'ERR_CRYPTO_OPERATION_FAILED',
    });
  }
  // A modified ML-KEM ciphertext is implicitly rejected and yields a
  // different shared secret.
  const tampered = Buffer.from(ciphertext);
  tampered[0] ^= 1;
  assert.notDeepStrictEqual(decapsulate(privateKey, tampered),
                            decapsulate(privateKey, ciphertext));
  // The traditional ciphertext must be a valid group element.
  if (type !== 'mlkem768-x25519') {
    const badPoint = Buffer.from(ciphertext);
    badPoint[pqCiphertextLength] = 0x02;  // Compressed points are rejected.
    assert.throws(() => decapsulate(privateKey, badPoint), {
      code: 'ERR_CRYPTO_OPERATION_FAILED',
    });
    badPoint[pqCiphertextLength] = 0x04;
    badPoint[badPoint.length - 1] ^= 1;  // Not on the curve.
    assert.throws(() => decapsulate(privateKey, badPoint), {
      code: 'ERR_CRYPTO_OPERATION_FAILED',
    });
  }

  // Hybrid KEM keys cannot be used for anything but key encapsulation.
  const data = Buffer.from('data');
  assert.throws(() => crypto.sign(null, data, privateKey), invalidKeyType);
  assert.throws(() => crypto.verify(null, data, publicKey, Buffer.alloc(64)),
                invalidKeyType);
  assert.throws(() => crypto.createSign('sha256').update(data).sign(privateKey),
                invalidKeyType);
  assert.throws(() => crypto.publicEncrypt(publicKey, data), invalidKeyType);
  assert.throws(() => crypto.privateDecrypt(privateKey, data), invalidKeyType);
  assert.throws(() => crypto.diffieHellman({ privateKey, publicKey }),
                invalidKeyType);
  assert.throws(() => crypto.sign(null, data, {
    key: privateJwk, format: 'jwk',
  }), invalidKeyType);
  const cert = new crypto.X509Certificate(
    fixtures.readKey('agent1-cert.pem'));
  assert.strictEqual(cert.checkPrivateKey(privateKey), false);
  assert.throws(() => cert.verify(publicKey), invalidKeyType);

  // Conversion to and from CryptoKey.
  const usages = {
    public: ['encapsulateBits'],
    private: ['decapsulateBits'],
  };
  const publicCryptoKey = publicKey.toCryptoKey(name, true, usages.public);
  const privateCryptoKey = privateKey.toCryptoKey(name, true, usages.private);
  assert.strictEqual(publicCryptoKey.algorithm.name, name);
  assert(KeyObject.from(publicCryptoKey).equals(publicKey));
  assert(KeyObject.from(privateCryptoKey).equals(privateKey));
  const fromSubtle = await subtle.encapsulateBits(name, publicCryptoKey);
  assert.deepStrictEqual(
    decapsulate(privateKey, Buffer.from(fromSubtle.ciphertext)),
    Buffer.from(fromSubtle.sharedKey));
  const fromNode = encapsulate(publicKey);
  assert.deepStrictEqual(
    Buffer.from(await subtle.decapsulateBits(
      name, privateCryptoKey, fromNode.ciphertext)),
    fromNode.sharedKey);
  assert.throws(() => publicKey.toCryptoKey('ML-KEM-768', true, usages.public),
                { name: 'DataError' });
  assert.throws(() => privateKey.toCryptoKey('X25519', true, ['deriveBits']),
                { name: 'DataError' });
  // A key of one hybrid KEM cannot be used as another hybrid KEM's key.
  const otherName = algorithms.find((other) => other.name !== name).name;
  assert.throws(() => publicKey.toCryptoKey(otherName, true, usages.public),
                { name: 'DataError', message: 'Invalid key type' });
  assert.throws(() => privateKey.toCryptoKey(otherName, true, usages.private),
                { name: 'DataError', message: 'Invalid key type' });

  // KeyObjects can be transferred to other threads.
  const { port1, port2 } = new MessageChannel();
  port1.postMessage({ publicKey, privateKey });
  const [received] = await once(port2, 'message');
  port1.close();
  assert(received.publicKey.equals(publicKey));
  assert(received.privateKey.equals(privateKey));
  assertRoundTrip(received.publicKey, privateKey, algorithm);
}

// Keys of different hybrid KEMs, or of a hybrid KEM and its ML-KEM component,
// are never equal.
{
  const seed = Buffer.alloc(32, 1);
  const keys = algorithms.map(({ type }) => createPrivateKey({
    key: seed, format: 'raw-seed', asymmetricKeyType: type,
  }));
  assert(!keys[0].equals(keys[1]));
  assert(!keys[1].equals(keys[2]));
  const mlKem = generateKeyPairSync('ml-kem-768').privateKey;
  assert(!keys[0].equals(mlKem));
  assert(!mlKem.equals(keys[0]));
  // A hybrid KEM ciphertext cannot be decapsulated with a different hybrid.
  const { ciphertext } = encapsulate(keys[0]);
  assert.throws(() => decapsulate(keys[1], ciphertext), {
    code: 'ERR_CRYPTO_OPERATION_FAILED',
  });
}

// Encapsulating to a public key whose X25519 component has low order fails,
// because the X25519 shared secret is all zeros.
{
  const raw = generateKeyPairSync('mlkem768-x25519').publicKey
    .export({ format: 'raw-public' });
  raw.fill(0, raw.length - 32);
  const lowOrder = createPublicKey({
    key: raw,
    format: 'raw-public',
    asymmetricKeyType: 'mlkem768-x25519',
  });
  assert.throws(() => encapsulate(lowOrder), {
    code: 'ERR_CRYPTO_OPERATION_FAILED',
    message: 'Encapsulation failed',
  });
}

assert.throws(() => generateKeyPairSync('MLKEM768-X25519'), {
  code: 'ERR_INVALID_ARG_VALUE',
});
assert.throws(() => createPublicKey({
  key: Buffer.alloc(1216),
  format: 'raw-public',
  asymmetricKeyType: 'MLKEM768-X25519',
}), { code: 'ERR_INVALID_ARG_VALUE', message: /Invalid asymmetricKeyType/ });

(async () => {
  for (const algorithm of algorithms)
    await testAlgorithm(algorithm);
})().then(common.mustCall());
