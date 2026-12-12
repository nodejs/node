'use strict';

// Web Crypto bindings for the concrete PQ/T hybrid KEMs. The key material,
// key derivation, encapsulation and decapsulation are implemented natively
// (src/crypto/crypto_hybrid_kem.cc), following
// https://www.ietf.org/archive/id/draft-irtf-cfrg-concrete-hybrid-kems-04.html

const {
  StringPrototypeToLowerCase,
  TypedArrayPrototypeGetBuffer,
} = primordials;

const {
  kCryptoJobWebCrypto,
  KEMDecapsulateJob,
  KEMEncapsulateJob,
  kKeyFormatRawPublic,
  kKeyFormatRawSeed,
  NamedKeyPairGenJob,
} = internalBinding('crypto');

const {
  getUsagesMask,
  jobPromise,
  toUsagesSet,
} = require('internal/crypto/util');

const {
  lazyDOMException,
} = require('internal/util');

const {
  getCryptoKeyHandle,
  getCryptoKeyType,
  InternalCryptoKey,
} = require('internal/crypto/keys');

const {
  createKeyUsages,
  getKeyPairUsages,
  importAsymmetricKeyHandle,
  importJwkKey,
  importRawKey,
  validateJwk,
  validateKeyUsages,
  validateUsagesNotEmpty,
  verifyAcceptableKeyUse,
} = require('internal/crypto/webcrypto_util');

const kUsages = createKeyUsages(
  ['encapsulateKey', 'encapsulateBits'],
  ['decapsulateKey', 'decapsulateBits']);

/**
 * Implements generateKey for Hybrid KEM algorithms.
 * @param {object} algorithm
 * @param {boolean} extractable
 * @param {string[]} usages
 * @returns {Promise<{ publicKey: CryptoKey, privateKey: CryptoKey }>}
 */
function kemHybridGenerateKey(algorithm, extractable, usages) {
  const { name } = algorithm;
  const usagesSet = validateKeyUsages(usages, kUsages.keygen, name);

  const keyUsages = getKeyPairUsages(usagesSet, kUsages);
  validateUsagesNotEmpty(keyUsages.private);

  return jobPromise(() => new NamedKeyPairGenJob(
    kCryptoJobWebCrypto,
    name,
    { name },
    getUsagesMask(keyUsages.public),
    getUsagesMask(keyUsages.private),
    extractable));
}

/**
 * Implements importKey for Hybrid KEM algorithms.
 * @param {'KeyObjectHandle' | 'raw-public' | 'raw-seed' | 'jwk'} format
 * @param {ArrayBuffer | ArrayBufferView | object} keyData
 * @param {object} algorithm
 * @param {boolean} extractable
 * @param {string[]} usages
 * @returns {CryptoKey | undefined}
 */
function kemHybridImportKey(format, keyData, algorithm, extractable, usages) {
  const { name } = algorithm;
  const keyType = StringPrototypeToLowerCase(name);
  const usagesSet = toUsagesSet(usages);
  let handle;
  switch (format) {
    case 'KeyObjectHandle':
      handle = importAsymmetricKeyHandle(
        format, keyData, name, usagesSet, kUsages);
      break;
    case 'raw-public':
    case 'raw-seed': {
      const isPublic = format === 'raw-public';
      verifyAcceptableKeyUse(
        name,
        usagesSet,
        isPublic ? kUsages.public : kUsages.private);
      handle = importRawKey(isPublic, keyData,
                            isPublic ? kKeyFormatRawPublic : kKeyFormatRawSeed,
                            keyType);
      break;
    }
    case 'jwk': {
      const isPublic = keyData.priv === undefined;
      verifyAcceptableKeyUse(
        name,
        usagesSet,
        isPublic ? kUsages.public : kUsages.private);

      validateJwk(keyData, 'AKP', extractable, usagesSet, 'enc');

      if (keyData.alg !== name)
        throw lazyDOMException(
          'JWK "alg" Parameter and algorithm name mismatch', 'DataError');

      handle = importJwkKey(isPublic, keyData);
      break;
    }
    default:
      return undefined;
  }

  if (handle.getAsymmetricKeyType() !== keyType) {
    throw lazyDOMException('Invalid key type', 'DataError');
  }

  return new InternalCryptoKey(
    handle,
    { name },
    getUsagesMask(usagesSet),
    extractable);
}

/**
 * Implements exportKey for the raw formats of Hybrid KEM algorithms.
 * @param {CryptoKey} key
 * @param {'raw-public' | 'raw-seed'} format
 * @returns {ArrayBuffer}
 */
function kemHybridExportKey(key, format) {
  try {
    const handle = getCryptoKeyHandle(key);
    return TypedArrayPrototypeGetBuffer(
      format === 'raw-seed' ? handle.rawSeed() : handle.rawPublicKey());
  } catch (err) {
    throw lazyDOMException(
      'The operation failed for an operation-specific reason',
      { name: 'OperationError', cause: err });
  }
}

/**
 * Implements encapsulateBits for Hybrid KEM algorithms.
 * @param {CryptoKey} encapsulationKey
 * @returns {Promise<{ sharedKey: ArrayBuffer, ciphertext: ArrayBuffer }>}
 */
function kemHybridEncaps(encapsulationKey) {
  if (getCryptoKeyType(encapsulationKey) !== 'public') {
    throw lazyDOMException('Key must be a public key', 'InvalidAccessError');
  }

  return jobPromise(() => new KEMEncapsulateJob(
    kCryptoJobWebCrypto,
    getCryptoKeyHandle(encapsulationKey),
    undefined,
    undefined,
    undefined,
    undefined));
}

/**
 * Implements decapsulateBits for Hybrid KEM algorithms.
 * @param {CryptoKey} decapsulationKey
 * @param {ArrayBuffer | ArrayBufferView} ciphertext
 * @returns {Promise<ArrayBuffer>}
 */
function kemHybridDecaps(decapsulationKey, ciphertext) {
  if (getCryptoKeyType(decapsulationKey) !== 'private') {
    throw lazyDOMException('Key must be a private key', 'InvalidAccessError');
  }

  return jobPromise(() => new KEMDecapsulateJob(
    kCryptoJobWebCrypto,
    getCryptoKeyHandle(decapsulationKey),
    undefined,
    undefined,
    undefined,
    undefined,
    ciphertext));
}

module.exports = {
  kemHybridDecaps,
  kemHybridEncaps,
  kemHybridExportKey,
  kemHybridGenerateKey,
  kemHybridImportKey,
};
