'use strict';

const {
  FunctionPrototypeCall,
  NumberIsInteger,
  ObjectFreeze,
  SafeMap,
  SafeSet,
  Symbol,
} = primordials;

const { Buffer } = require('buffer');

const {
  codes: {
    ERR_CRYPTO_INVALID_STATE,
    ERR_ILLEGAL_CONSTRUCTOR,
    ERR_INVALID_ARG_VALUE,
  },
} = require('internal/errors');

const {
  validateFunction,
  validateObject,
  validateUint32,
} = require('internal/validators');

const {
  emitExperimentalWarning,
} = require('internal/util');

const {
  HpkeContext,
  HpkeOpenJob,
  HpkeSealJob,
  hpkeDeriveKeyPair,
  hpkeIsSupported,
  kCryptoJobAsync,
  kCryptoJobSync,
} = internalBinding('crypto');

const {
  createPublicKey,
  preparePrivateKey,
  preparePublicOrPrivateKey,
  PrivateKeyObject,
} = require('internal/crypto/keys');

const {
  captureNodeKeyOperation,
  loadObservedKey,
  publishCapturedOperation,
  publishNodeKeyOperation,
} = require('internal/crypto/diagnostics');

const {
  getArrayBufferOrView,
} = require('internal/crypto/util');

// Identifiers from draft-ietf-hpke-hpke-06 and draft-ietf-hpke-pq-05.
const kKems = new SafeMap([
  ['P-256', 0x0010],
  ['P-384', 0x0011],
  ['P-521', 0x0012],
  ['X25519', 0x0020],
  ['X448', 0x0021],
  ['ML-KEM-512', 0x0040],
  ['ML-KEM-768', 0x0041],
  ['ML-KEM-1024', 0x0042],
  ['MLKEM768-P256', 0x0050],
  ['MLKEM1024-P384', 0x0051],
  ['MLKEM768-X25519', 0x647A],
]);

const kKdfs = new SafeMap([
  ['HKDF-SHA256', 0x0001],
  ['HKDF-SHA384', 0x0002],
  ['HKDF-SHA512', 0x0003],
  ['SHAKE128', 0x0010],
  ['SHAKE256', 0x0011],
  ['TurboSHAKE128', 0x0012],
  ['TurboSHAKE256', 0x0013],
]);

const kExportOnly = 0xFFFF;

const kAeads = new SafeMap([
  ['AES-128-GCM', 0x0001],
  ['AES-256-GCM', 0x0002],
  ['ChaCha20-Poly1305', 0x0003],
  ['export-only', kExportOnly],
]);

function idSet(map) {
  const ids = new SafeSet();
  for (const { 1: id } of map) ids.add(id);
  return ids;
}

const kKemIds = idSet(kKems);
const kKdfIds = idSet(kKdfs);
const kAeadIds = idSet(kAeads);

const kEmpty = Buffer.alloc(0);
const kConstructToken = Symbol('kConstructToken');

function warn() {
  emitExperimentalWarning('crypto.hpke');
}

// Returns the numeric identifier for a name or identifier, or undefined if it
// is not known.
function lookupId(names, ids, value) {
  if (typeof value === 'string') return names.get(value);
  if (NumberIsInteger(value) && ids.has(value)) return value;
  return undefined;
}

function getId(names, ids, value, name) {
  const id = lookupId(names, ids, value);
  if (id === undefined) {
    throw new ERR_INVALID_ARG_VALUE(name, value,
                                    'is not a supported identifier');
  }
  return id;
}

function getKemId(kem, name = 'kem') {
  return getId(kKems, kKemIds, kem, name);
}

function getSuite(suite) {
  validateObject(suite, 'suite');
  return {
    kem: getKemId(suite.kem, 'suite.kem'),
    kdf: getId(kKdfs, kKdfIds, suite.kdf, 'suite.kdf'),
    aead: getId(kAeads, kAeadIds, suite.aead, 'suite.aead'),
  };
}

function getSuiteForEncryption(suite) {
  const ids = getSuite(suite);
  if (ids.aead === kExportOnly) {
    throw new ERR_INVALID_ARG_VALUE(
      'suite.aead', suite.aead,
      'cannot be used to seal or open messages');
  }
  return ids;
}

function getOptionalBuffer(value, name) {
  if (value === undefined) return kEmpty;
  return getArrayBufferOrView(value, name);
}

function getSetupOptions(options) {
  if (options === undefined) return { info: kEmpty, psk: kEmpty, pskId: kEmpty };
  validateObject(options, 'options');
  return {
    info: getOptionalBuffer(options.info, 'options.info'),
    psk: getOptionalBuffer(options.psk, 'options.psk'),
    pskId: getOptionalBuffer(options.pskId, 'options.pskId'),
  };
}

// Loads the key prepared by preparePublicOrPrivateKey() or
// preparePrivateKey() for the diagnostics channel, and returns the key
// arguments of the native functions. Call this right before the operation.
function loadKey(keyType, prepared) {
  const {
    data,
    format,
    type,
    passphrase,
    namedCurve,
  } = loadObservedKey(keyType, prepared);
  return [data, format, type, passphrase, namedCurve];
}

// `operation` is the name that is published to the diagnostics channel and
// `caller` the public function whose call is published.
function runJob(job, callback, transform, caller, operation, keyData) {
  if (callback === undefined) {
    const { 0: err, 1: result } = job.run();
    if (err !== undefined) throw err;
    publishNodeKeyOperation(operation, keyData);
    return transform(result);
  }
  const message = captureNodeKeyOperation(caller, operation, keyData);
  job.ondone = (error, result) => {
    if (error) return FunctionPrototypeCall(callback, job, error);
    publishCapturedOperation(message);
    FunctionPrototypeCall(callback, job, null, transform(result));
  };
  job.run();
}

function sealResult(result) {
  const { 0: enc, 1: ciphertext } = result;
  return { enc, ciphertext };
}

function identity(result) {
  return result;
}

// Parses the trailing [options][, callback] arguments.
function getOptionsAndCallback(options, callback) {
  if (typeof options === 'function') {
    callback = options;
    options = undefined;
  }
  if (callback !== undefined) validateFunction(callback, 'callback');
  if (options !== undefined) validateObject(options, 'options');
  return { options, callback };
}

function seal(suite, publicKey, plaintext, options, callback) {
  warn();
  ({ options, callback } = getOptionsAndCallback(options, callback));
  const ids = getSuiteForEncryption(suite);
  const prepared = preparePublicOrPrivateKey(publicKey, 'publicKey');
  plaintext = getArrayBufferOrView(plaintext, 'plaintext');
  const { info, psk, pskId } = getSetupOptions(options);
  const aad = getOptionalBuffer(options?.aad, 'options.aad');
  const key = loadKey('public', prepared);
  const job = new HpkeSealJob(
    callback ? kCryptoJobAsync : kCryptoJobSync,
    ids.kem, ids.kdf, ids.aead,
    ...key,
    info, psk, pskId, aad, plaintext);
  return runJob(job, callback, sealResult, seal, 'hpke.seal', key[0]);
}

function open(suite, privateKey, enc, ciphertext, options, callback) {
  warn();
  ({ options, callback } = getOptionsAndCallback(options, callback));
  const ids = getSuiteForEncryption(suite);
  const prepared = preparePrivateKey(privateKey, 'privateKey');
  enc = getArrayBufferOrView(enc, 'enc');
  ciphertext = getArrayBufferOrView(ciphertext, 'ciphertext');
  const { info, psk, pskId } = getSetupOptions(options);
  const aad = getOptionalBuffer(options?.aad, 'options.aad');
  const key = loadKey('private', prepared);
  const job = new HpkeOpenJob(
    callback ? kCryptoJobAsync : kCryptoJobSync,
    ids.kem, ids.kdf, ids.aead,
    ...key,
    enc, info, psk, pskId, aad, ciphertext);
  return runJob(job, callback, identity, open, 'hpke.open', key[0]);
}

function exportSecret(handle, exporterContext, length) {
  exporterContext = getArrayBufferOrView(exporterContext, 'exporterContext');
  validateUint32(length, 'length', true);
  return handle.export(exporterContext, length);
}

class HpkeSender {
  #handle;
  #enc;
  #exportOnly;

  constructor(token, handle, enc, exportOnly) {
    if (token !== kConstructToken) throw new ERR_ILLEGAL_CONSTRUCTOR();
    this.#handle = handle;
    this.#enc = enc;
    this.#exportOnly = exportOnly;
  }

  get enc() {
    return Buffer.from(this.#enc);
  }

  seal(plaintext, aad) {
    if (this.#exportOnly)
      throw new ERR_CRYPTO_INVALID_STATE('seal');
    plaintext = getArrayBufferOrView(plaintext, 'plaintext');
    aad = getOptionalBuffer(aad, 'aad');
    return this.#handle.seal(plaintext, aad);
  }

  export(exporterContext, length) {
    return exportSecret(this.#handle, exporterContext, length);
  }
}

class HpkeRecipient {
  #handle;
  #exportOnly;

  constructor(token, handle, exportOnly) {
    if (token !== kConstructToken) throw new ERR_ILLEGAL_CONSTRUCTOR();
    this.#handle = handle;
    this.#exportOnly = exportOnly;
  }

  open(ciphertext, aad) {
    if (this.#exportOnly)
      throw new ERR_CRYPTO_INVALID_STATE('open');
    ciphertext = getArrayBufferOrView(ciphertext, 'ciphertext');
    aad = getOptionalBuffer(aad, 'aad');
    return this.#handle.open(ciphertext, aad);
  }

  export(exporterContext, length) {
    return exportSecret(this.#handle, exporterContext, length);
  }
}

function createSender(suite, publicKey, options) {
  warn();
  const ids = getSuite(suite);
  const prepared = preparePublicOrPrivateKey(publicKey, 'publicKey');
  const { info, psk, pskId } = getSetupOptions(options);
  const key = loadKey('public', prepared);
  const handle = new HpkeContext();
  const enc = handle.setupSender(
    ids.kem, ids.kdf, ids.aead, ...key, info, psk, pskId);
  publishNodeKeyOperation('hpke.createSender', key[0]);
  return new HpkeSender(kConstructToken, handle, enc,
                        ids.aead === kExportOnly);
}

function createRecipient(suite, privateKey, enc, options) {
  warn();
  const ids = getSuite(suite);
  const prepared = preparePrivateKey(privateKey, 'privateKey');
  enc = getArrayBufferOrView(enc, 'enc');
  const { info, psk, pskId } = getSetupOptions(options);
  const key = loadKey('private', prepared);
  const handle = new HpkeContext();
  handle.setupRecipient(
    ids.kem, ids.kdf, ids.aead, ...key, enc, info, psk, pskId);
  publishNodeKeyOperation('hpke.createRecipient', key[0]);
  return new HpkeRecipient(kConstructToken, handle,
                           ids.aead === kExportOnly);
}

function deriveKeyPair(kem, ikm) {
  warn();
  const id = getKemId(kem);
  ikm = getArrayBufferOrView(ikm, 'ikm');
  const handle = hpkeDeriveKeyPair(id, ikm);
  publishNodeKeyOperation('hpke.deriveKeyPair', handle);
  const privateKey = new PrivateKeyObject(handle);
  return { publicKey: createPublicKey(privateKey), privateKey };
}

function isSupported(suite) {
  warn();
  validateObject(suite, 'suite');
  const kem = lookupId(kKems, kKemIds, suite.kem);
  const kdf = lookupId(kKdfs, kKdfIds, suite.kdf);
  const aead = lookupId(kAeads, kAeadIds, suite.aead);
  if (kem === undefined || kdf === undefined || aead === undefined)
    return false;
  return hpkeIsSupported(kem, kdf, aead);
}

module.exports = ObjectFreeze({
  __proto__: null,
  createRecipient,
  createSender,
  deriveKeyPair,
  isSupported,
  open,
  seal,
});
