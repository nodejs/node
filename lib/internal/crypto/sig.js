'use strict';

const {
  FunctionPrototypeCall,
  ObjectSetPrototypeOf,
} = primordials;

const {
  codes: {
    ERR_CRYPTO_SIGN_KEY_REQUIRED,
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
  },
} = require('internal/errors');

const {
  validateFunction,
  validateEncoding,
  validateString,
} = require('internal/validators');

const {
  Sign: _Sign,
  SignJob,
  Verify: _Verify,
  kCryptoJobAsync,
  kCryptoJobSync,
  kSigEncDER,
  kSigEncP1363,
  kSignJobModeSign,
  kSignJobModeVerify,
} = internalBinding('crypto');

const {
  getArrayBufferOrView,
  kHandle,
} = require('internal/crypto/util');

const {
  preparePrivateKey,
  preparePublicOrPrivateKey,
} = require('internal/crypto/keys');
const {
  captureNodeKeyOperation,
  publishCapturedOperation,
  publishNodeKeyOperation,
} = require('internal/crypto/diagnostics');

const { Writable } = require('stream');

const { Buffer } = require('buffer');

const {
  isArrayBufferView,
} = require('internal/util/types');

const constants = internalBinding('constants').crypto;

function Sign(algorithm, options) {
  if (!(this instanceof Sign))
    return new Sign(algorithm, options);
  validateString(algorithm, 'algorithm');
  this[kHandle] = new _Sign();
  this[kHandle].init(algorithm);

  FunctionPrototypeCall(Writable, this, options);
}

ObjectSetPrototypeOf(Sign.prototype, Writable.prototype);
ObjectSetPrototypeOf(Sign, Writable);

Sign.prototype._write = function _write(chunk, encoding, callback) {
  this.update(chunk, encoding);
  callback();
};

Sign.prototype.update = function update(data, encoding) {
  if (typeof data === 'string') {
    validateEncoding(data, encoding);
  } else if (!isArrayBufferView(data)) {
    throw new ERR_INVALID_ARG_TYPE(
      'data', ['string', 'Buffer', 'TypedArray', 'DataView'], data);
  }

  this[kHandle].update(data, encoding);
  return this;
};

function getPadding(options, name = 'options') {
  return getIntOption('padding', options, name);
}

function getSaltLength(options) {
  let saltLength = getIntOption('saltLength', options, 'options');
  if (options.padding === constants.RSA_PKCS1_PSS_PADDING && saltLength === undefined) {
    saltLength = constants.RSA_PSS_SALTLEN_MAX_SIGN;
  }
  return saltLength;
}

function getDSASignatureEncoding(options) {
  if (typeof options === 'object') {
    const { dsaEncoding = 'der' } = options;
    if (dsaEncoding === 'der')
      return kSigEncDER;
    else if (dsaEncoding === 'ieee-p1363')
      return kSigEncP1363;
    throw new ERR_INVALID_ARG_VALUE('options.dsaEncoding', dsaEncoding);
  }

  return kSigEncDER;
}

function getContext(options) {
  if (options?.context === undefined) {
    return undefined;
  }

  if (!isArrayBufferView(options.context)) {
    throw new ERR_INVALID_ARG_TYPE(
      'options.context', ['Buffer', 'TypedArray', 'DataView'], options.context);
  }

  return options.context;
}

function getIntOption(option, options, name) {
  const value = options[option];
  if (value !== undefined) {
    if (value === value >> 0) {
      return value;
    }
    throw new ERR_INVALID_ARG_VALUE(`${name}.${option}`, value);
  }
  return undefined;
}

Sign.prototype.sign = function sign(privateKey, encoding) {
  if (!privateKey)
    throw new ERR_CRYPTO_SIGN_KEY_REQUIRED();

  const { data, format, type, passphrase, namedCurve } =
    preparePrivateKey(privateKey, 'privateKey');

  // Options specific to RSA
  const rsaPadding = getPadding(privateKey);
  const pssSaltLength = getSaltLength(privateKey);

  // Options specific to (EC)DSA
  const dsaSigEnc = getDSASignatureEncoding(privateKey);

  const ret = this[kHandle].sign(data, format, type,
                                 passphrase, namedCurve,
                                 rsaPadding,
                                 pssSaltLength, dsaSigEnc);
  publishNodeKeyOperation('sign', 'private', data, format, type, passphrase,
                          namedCurve);

  if (encoding && encoding !== 'buffer')
    return ret.toString(encoding);

  return ret;
};

function signOneShot(algorithm, data, key, callback) {
  if (algorithm != null)
    validateString(algorithm, 'algorithm');

  if (callback !== undefined)
    validateFunction(callback, 'callback');

  data = getArrayBufferOrView(data, 'data');

  if (!key)
    throw new ERR_CRYPTO_SIGN_KEY_REQUIRED();

  // Options specific to RSA
  const rsaPadding = getPadding(key);
  const pssSaltLength = getSaltLength(key);

  // Options specific to (EC)DSA
  const dsaSigEnc = getDSASignatureEncoding(key);

  // Options specific to Ed448 and ML-DSA
  const context = getContext(key);

  const {
    data: keyData,
    format: keyFormat,
    type: keyType,
    passphrase: keyPassphrase,
    namedCurve: keyNamedCurve,
  } = preparePrivateKey(key);

  const job = new SignJob(
    callback ? kCryptoJobAsync : kCryptoJobSync,
    kSignJobModeSign,
    keyData,
    keyFormat,
    keyType,
    keyPassphrase,
    keyNamedCurve,
    data,
    algorithm,
    pssSaltLength,
    rsaPadding,
    dsaSigEnc,
    context,
    undefined);

  if (!callback) {
    const { 0: err, 1: signature } = job.run();
    if (err !== undefined)
      throw err;

    publishNodeKeyOperation('sign', 'private', keyData, keyFormat, keyType,
                            keyPassphrase, keyNamedCurve);
    return Buffer.from(signature);
  }

  const message = captureNodeKeyOperation(signOneShot, 'sign', 'private',
                                          keyData, keyFormat, keyType,
                                          keyPassphrase, keyNamedCurve);
  job.ondone = (error, signature) => {
    if (error) return FunctionPrototypeCall(callback, job, error);
    publishCapturedOperation(message);
    FunctionPrototypeCall(callback, job, null, Buffer.from(signature));
  };
  job.run();
}

function Verify(algorithm, options) {
  if (!(this instanceof Verify))
    return new Verify(algorithm, options);
  validateString(algorithm, 'algorithm');
  this[kHandle] = new _Verify();
  this[kHandle].init(algorithm);

  FunctionPrototypeCall(Writable, this, options);
}

ObjectSetPrototypeOf(Verify.prototype, Writable.prototype);
ObjectSetPrototypeOf(Verify, Writable);

Verify.prototype._write = Sign.prototype._write;
Verify.prototype.update = Sign.prototype.update;

Verify.prototype.verify = function verify(key, signature, sigEncoding) {
  const {
    data,
    format,
    type,
    passphrase,
    namedCurve,
  } = preparePublicOrPrivateKey(key, 'key');

  // Options specific to RSA
  const rsaPadding = getPadding(key);
  const pssSaltLength = getSaltLength(key);

  // Options specific to (EC)DSA
  const dsaSigEnc = getDSASignatureEncoding(key);

  signature = getArrayBufferOrView(signature, 'signature', sigEncoding);

  const ret = this[kHandle].verify(data, format, type,
                                   passphrase, namedCurve,
                                   signature,
                                   rsaPadding, pssSaltLength, dsaSigEnc);
  publishNodeKeyOperation('verify', 'public', data, format, type, passphrase,
                          namedCurve);
  return ret;
};

function verifyOneShot(algorithm, data, key, signature, callback) {
  if (algorithm != null)
    validateString(algorithm, 'algorithm');

  if (callback !== undefined)
    validateFunction(callback, 'callback');

  data = getArrayBufferOrView(data, 'data');

  // Options specific to RSA
  const rsaPadding = getPadding(key);
  const pssSaltLength = getSaltLength(key);

  // Options specific to (EC)DSA
  const dsaSigEnc = getDSASignatureEncoding(key);

  // Options specific to Ed448 and ML-DSA
  const context = getContext(key);

  signature = getArrayBufferOrView(signature, 'signature');

  const {
    data: keyData,
    format: keyFormat,
    type: keyType,
    passphrase: keyPassphrase,
    namedCurve: keyNamedCurve,
  } = preparePublicOrPrivateKey(key);

  const job = new SignJob(
    callback ? kCryptoJobAsync : kCryptoJobSync,
    kSignJobModeVerify,
    keyData,
    keyFormat,
    keyType,
    keyPassphrase,
    keyNamedCurve,
    data,
    algorithm,
    pssSaltLength,
    rsaPadding,
    dsaSigEnc,
    context,
    signature);

  if (!callback) {
    const { 0: err, 1: result } = job.run();
    if (err !== undefined)
      throw err;

    publishNodeKeyOperation('verify', 'public', keyData, keyFormat, keyType,
                            keyPassphrase, keyNamedCurve);
    return result;
  }

  const message = captureNodeKeyOperation(verifyOneShot, 'verify', 'public',
                                          keyData, keyFormat, keyType,
                                          keyPassphrase, keyNamedCurve);
  job.ondone = (error, result) => {
    if (error) return FunctionPrototypeCall(callback, job, error);
    publishCapturedOperation(message);
    FunctionPrototypeCall(callback, job, null, result);
  };
  job.run();
}

module.exports = {
  Sign,
  signOneShot,
  Verify,
  verifyOneShot,
  getIntOption,
  getPadding,
};
