'use strict';

const {
  FunctionPrototypeCall,
  NumberIsInteger,
  ObjectSetPrototypeOf,
  TypedArrayPrototypeFill,
  TypedArrayPrototypeGetByteLength,
} = primordials;

const {
  CipherBase,
  cipherScratch,
  privateDecrypt: _privateDecrypt,
  privateEncrypt: _privateEncrypt,
  publicDecrypt: _publicDecrypt,
  publicEncrypt: _publicEncrypt,
  getCipherInfo: _getCipherInfo,
} = internalBinding('crypto');

const {
  crypto: {
    RSA_PKCS1_OAEP_PADDING,
    RSA_PKCS1_PADDING,
  },
} = internalBinding('constants');

const {
  codes: {
    ERR_CRYPTO_INVALID_STATE,
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
    ERR_UNKNOWN_ENCODING,
  },
} = require('internal/errors');

const {
  validateEncoding,
  validateOneOf,
  validateUint32,
  validateObject,
  validateString,
} = require('internal/validators');

const {
  preparePrivateKey,
  preparePublicOrPrivateKey,
  prepareSecretKey,
} = require('internal/crypto/keys');
const {
  loadObservedKey,
  publishNodeKeyOperation,
} = require('internal/crypto/diagnostics');

const {
  getArrayBufferOrView,
  getStringOption,
  kHandle,
} = require('internal/crypto/util');

const {
  isArrayBufferView,
  isDataView,
} = require('internal/util/types');

const {
  FastBuffer,
  markAsUntransferable,
} = require('internal/buffer');

const {
  namespace: {
    isBuildingSnapshot,
    addSerializeCallback,
  },
} = require('internal/v8/startup_snapshot');

const LazyTransform = require('internal/streams/lazy_transform');

const { normalizeEncoding, kEmptyObject } = require('internal/util');

const { StringDecoder } = require('string_decoder');

const kCtsModes = ['CS1', 'CS2', 'CS3'];
const kXtsStandards = ['GB', 'IEEE'];

// Prevent detachment of the per-Environment AliasedUint8Array backing store
// and bind CipherBase prototype methods at load time so spoofed this[kHandle]
// objects can never intercept internal calls or leak the scratch buffer.
markAsUntransferable(cipherScratch.buffer);

const CipherBaseUpdate = CipherBase.prototype.update;
const CipherBaseUpdateSmall = CipherBase.prototype.updateSmall;
const CipherBaseFinal = CipherBase.prototype.final;
const CipherBaseSetAutoPadding = CipherBase.prototype.setAutoPadding;
const CipherBaseGetAuthTag = CipherBase.prototype.getAuthTag;
const CipherBaseSetAuthTag = CipherBase.prototype.setAuthTag;
const CipherBaseSetAAD = CipherBase.prototype.setAAD;

let cipherCache = { __proto__: null };
if (isBuildingSnapshot()) {
  addSerializeCallback(() => {
    cipherCache = { __proto__: null };
  });
}

function copyFromScratch(len) {
  let out;
  try {
    out = new FastBuffer(len);
  } catch (err) {
    TypedArrayPrototypeFill(cipherScratch, 0, 0, len);
    throw err;
  }
  for (let i = 0; i < len; i++) {
    out[i] = cipherScratch[i];
    cipherScratch[i] = 0;
  }
  return out;
}

function wrapOutput(ret) {
  if (ret === undefined) {
    return new FastBuffer(0);
  }
  if (typeof ret === 'number') {
    return copyFromScratch(ret);
  }
  return new FastBuffer(ret);
}

function rsaFunctionFor(method, defaultPadding, keyType, operation) {
  const keyName = keyType === 'private' ? 'privateKey' : undefined;
  return (key, buffer) => {
    const prepared = keyType === 'private' ?
      preparePrivateKey(key, keyName) :
      preparePublicOrPrivateKey(key, keyName);
    const padding = key.padding || defaultPadding;
    const { oaepHash, mgf1Hash, encoding } = key;
    let { oaepLabel } = key;
    if (oaepHash !== undefined)
      validateString(oaepHash, 'key.oaepHash');
    if (mgf1Hash !== undefined)
      validateString(mgf1Hash, 'key.mgf1Hash');
    if (oaepLabel !== undefined)
      oaepLabel = getArrayBufferOrView(oaepLabel, 'key.oaepLabel', encoding);
    buffer = getArrayBufferOrView(buffer, 'buffer', encoding);
    const { format, type, data, passphrase, namedCurve } =
      loadObservedKey(keyType, prepared);
    const ret = method(data, format, type, passphrase, namedCurve, buffer,
                       padding, oaepHash, oaepLabel, mgf1Hash);
    publishNodeKeyOperation(operation, data);
    return ret;
  };
}

const publicEncrypt = rsaFunctionFor(_publicEncrypt, RSA_PKCS1_OAEP_PADDING,
                                     'public', 'publicEncrypt');
const publicDecrypt = rsaFunctionFor(_publicDecrypt, RSA_PKCS1_PADDING,
                                     'public', 'publicDecrypt');
const privateEncrypt = rsaFunctionFor(_privateEncrypt, RSA_PKCS1_PADDING,
                                      'private', 'privateEncrypt');
const privateDecrypt = rsaFunctionFor(_privateDecrypt, RSA_PKCS1_OAEP_PADDING,
                                      'private', 'privateDecrypt');

function getDecoder(decoder, encoding) {
  const normalizedEncoding = normalizeEncoding(encoding);
  decoder ||= new StringDecoder(encoding);
  if (decoder.encoding !== normalizedEncoding) {
    if (normalizedEncoding === undefined) {
      throw new ERR_UNKNOWN_ENCODING(encoding);
    }
    throw new ERR_INVALID_ARG_VALUE(
      'outputEncoding',
      encoding,
      `cannot be changed from '${decoder.encoding}'`,
    );
  }
  return decoder;
}

function getUIntOption(options, key) {
  let value;
  if (options && (value = options[key]) != null) {
    if (value >>> 0 !== value)
      throw new ERR_INVALID_ARG_VALUE(`options.${key}`, value);
    // Coerce -0 to +0.
    return value + 0;
  }
  return -1;
}

function initCipherBase(self, cipher, credential, options, isEncrypt, iv) {
  let authTagLength = -1;
  let ctsMode;
  let xtsStandard;
  if (options != null) {
    authTagLength = getUIntOption(options, 'authTagLength');
    ctsMode = getStringOption(options, 'ctsMode') ?? undefined;
    xtsStandard = getStringOption(options, 'xtsStandard') ?? undefined;
    if (ctsMode !== undefined)
      validateOneOf(ctsMode, 'options.ctsMode', kCtsModes);
    if (xtsStandard !== undefined)
      validateOneOf(xtsStandard, 'options.xtsStandard', kXtsStandards);
  }

  const cachedId = cipherCache[cipher];
  const cipherId = cachedId === undefined ? -1 : cachedId;

  if (ctsMode === undefined && xtsStandard === undefined) {
    self[kHandle] = new CipherBase(
      isEncrypt, cipher, credential, iv, authTagLength, cipherId, cipherCache);
  } else {
    self[kHandle] = new CipherBase(
      isEncrypt,
      cipher,
      credential,
      iv,
      authTagLength,
      cipherId,
      cipherCache,
      ctsMode,
      xtsStandard);
  }
  self._decoder = null;

  FunctionPrototypeCall(LazyTransform, self, options);
}

function initCipherWithIV(self, cipher, key, options, isEncrypt, iv) {
  validateString(cipher, 'cipher');
  if (options === undefined) {
    if (!isArrayBufferView(key)) {
      key = prepareSecretKey(key, undefined);
    }
    if (iv !== null && !isArrayBufferView(iv)) {
      iv = getArrayBufferOrView(iv, 'iv');
    }
    const cachedId = cipherCache[cipher];
    self[kHandle] = new CipherBase(
      isEncrypt,
      cipher,
      key,
      iv,
      -1,
      cachedId === undefined ? -1 : cachedId,
      cipherCache);
    self._decoder = null;
    self._options = undefined;
    return;
  }
  const encoding = getStringOption(options, 'encoding');
  key = prepareSecretKey(key, encoding);
  iv = iv === null ? null : getArrayBufferOrView(iv, 'iv');
  initCipherBase(self, cipher, key, options, isEncrypt, iv);
}

// The Cipher class is part of the legacy Node.js crypto API. It exposes
// a stream-based encryption/decryption model. For backwards compatibility
// the Cipher class is defined using the legacy function syntax rather than
// ES6 classes.

function _transform(chunk, encoding, callback) {
  let ret;
  if (typeof chunk !== 'string' &&
      isArrayBufferView(chunk) &&
      !isDataView(chunk) &&
      TypedArrayPrototypeGetByteLength(chunk) <= 64) {
    const len = FunctionPrototypeCall(
      CipherBaseUpdateSmall, this[kHandle], chunk);
    ret = len >= 0 ?
      (len === 0 ? new FastBuffer(0) : copyFromScratch(len)) :
      wrapOutput(
        FunctionPrototypeCall(CipherBaseUpdate, this[kHandle], chunk, encoding),
      );
  } else {
    ret = wrapOutput(
      FunctionPrototypeCall(CipherBaseUpdate, this[kHandle], chunk, encoding),
    );
  }
  this.push(ret);
  callback();
}

function _flush(callback) {
  try {
    const len = FunctionPrototypeCall(CipherBaseFinal, this[kHandle]);
    this.push(len === 0 ? new FastBuffer(0) : copyFromScratch(len));
  } catch (e) {
    callback(e);
    return;
  }
  callback();
}

function update(data, inputEncoding, outputEncoding) {
  let ret;
  if (typeof data === 'string') {
    validateEncoding(data, inputEncoding);
    ret = wrapOutput(
      FunctionPrototypeCall(CipherBaseUpdate, this[kHandle], data, inputEncoding),
    );
  } else if (isArrayBufferView(data)) {
    if (!isDataView(data) && TypedArrayPrototypeGetByteLength(data) <= 64) {
      const len = FunctionPrototypeCall(
        CipherBaseUpdateSmall, this[kHandle], data);
      ret = len >= 0 ?
        (len === 0 ? new FastBuffer(0) : copyFromScratch(len)) :
        wrapOutput(
          FunctionPrototypeCall(CipherBaseUpdate, this[kHandle], data, undefined),
        );
    } else {
      ret = wrapOutput(
        FunctionPrototypeCall(CipherBaseUpdate, this[kHandle], data, undefined),
      );
    }
  } else {
    throw new ERR_INVALID_ARG_TYPE(
      'data', ['string', 'Buffer', 'TypedArray', 'DataView'], data);
  }

  if (outputEncoding && outputEncoding !== 'buffer') {
    this._decoder = getDecoder(this._decoder, outputEncoding);
    return this._decoder.write(ret);
  }

  return ret;
}

function final(outputEncoding) {
  const len = FunctionPrototypeCall(CipherBaseFinal, this[kHandle]);
  const ret = len === 0 ? new FastBuffer(0) : copyFromScratch(len);

  if (outputEncoding && outputEncoding !== 'buffer') {
    this._decoder = getDecoder(this._decoder, outputEncoding);
    return this._decoder.end(ret);
  }

  return ret;
}

function setAutoPadding(ap) {
  if (!FunctionPrototypeCall(CipherBaseSetAutoPadding, this[kHandle], !!ap))
    throw new ERR_CRYPTO_INVALID_STATE('setAutoPadding');
  return this;
}

function getAuthTag() {
  const len = FunctionPrototypeCall(CipherBaseGetAuthTag, this[kHandle]);
  if (len < 0)
    throw new ERR_CRYPTO_INVALID_STATE('getAuthTag');
  return len === 0 ? new FastBuffer(0) : copyFromScratch(len);
}

function setAuthTag(tagbuf, encoding) {
  if (!isArrayBufferView(tagbuf)) {
    tagbuf = getArrayBufferOrView(tagbuf, 'buffer', encoding);
  }
  if (!FunctionPrototypeCall(CipherBaseSetAuthTag, this[kHandle], tagbuf))
    throw new ERR_CRYPTO_INVALID_STATE('setAuthTag');
  return this;
}

function setAAD(aadbuf, options) {
  let plaintextLength = -1;
  if (options === undefined) {
    if (!isArrayBufferView(aadbuf)) {
      aadbuf = getArrayBufferOrView(aadbuf, 'aadbuf', undefined);
    }
  } else {
    const encoding = getStringOption(options, 'encoding');
    plaintextLength = getUIntOption(options, 'plaintextLength');
    aadbuf = getArrayBufferOrView(aadbuf, 'aadbuf', encoding);
  }
  if (!FunctionPrototypeCall(
    CipherBaseSetAAD, this[kHandle], aadbuf, plaintextLength)) {
    throw new ERR_CRYPTO_INVALID_STATE('setAAD');
  }
  return this;
}

// The Cipheriv class is part of the legacy Node.js crypto API. It exposes
// a stream-based encryption/decryption model. For backwards compatibility
// the Cipheriv class is defined using the legacy function syntax rather than
// ES6 classes.

function Cipheriv(cipher, key, iv, options) {
  if (new.target === undefined && !(this instanceof Cipheriv))
    return new Cipheriv(cipher, key, iv, options);

  initCipherWithIV(this, cipher, key, options, true, iv);
}

function addCipherPrototypeFunctions(constructor) {
  constructor.prototype._transform = _transform;
  constructor.prototype._flush = _flush;
  constructor.prototype.update = update;
  constructor.prototype.final = final;
  constructor.prototype.setAutoPadding = setAutoPadding;
  if (constructor === Cipheriv) {
    constructor.prototype.getAuthTag = getAuthTag;
  } else {
    constructor.prototype.setAuthTag = setAuthTag;
  }
  constructor.prototype.setAAD = setAAD;
}

ObjectSetPrototypeOf(Cipheriv.prototype, LazyTransform.prototype);
ObjectSetPrototypeOf(Cipheriv, LazyTransform);
addCipherPrototypeFunctions(Cipheriv);

// The Decipheriv class is part of the legacy Node.js crypto API. It exposes
// a stream-based encryption/decryption model. For backwards compatibility
// the Decipheriv class is defined using the legacy function syntax rather than
// ES6 classes.
function Decipheriv(cipher, key, iv, options) {
  if (new.target === undefined && !(this instanceof Decipheriv))
    return new Decipheriv(cipher, key, iv, options);

  initCipherWithIV(this, cipher, key, options, false, iv);
}

ObjectSetPrototypeOf(Decipheriv.prototype, LazyTransform.prototype);
ObjectSetPrototypeOf(Decipheriv, LazyTransform);
addCipherPrototypeFunctions(Decipheriv);

const kMinNid = 1;
const kMaxNid = 2_147_483_647;
function getCipherInfo(nameOrNid, options = kEmptyObject) {
  validateObject(options, 'options');
  let { keyLength, ivLength } = options;
  if (keyLength !== undefined) {
    validateUint32(keyLength, 'options.keyLength');
    // Coerce -0 to +0.
    keyLength += 0;
  }
  if (ivLength !== undefined) {
    validateUint32(ivLength, 'options.ivLength');
    // Coerce -0 to +0.
    ivLength += 0;
  }

  const type = typeof nameOrNid;

  if (type === 'string') {
    if (nameOrNid.length === 0) return undefined;
    return _getCipherInfo(nameOrNid, keyLength, ivLength);
  } else if (type === 'number') {
    if (!NumberIsInteger(nameOrNid) || nameOrNid < kMinNid || nameOrNid > kMaxNid) {
      return undefined;
    }
    return _getCipherInfo(nameOrNid, keyLength, ivLength);
  }

  throw new ERR_INVALID_ARG_TYPE(
    'nameOrNid',
    ['string', 'number'],
    nameOrNid);
}

module.exports = {
  Cipheriv,
  Decipheriv,
  privateDecrypt,
  privateEncrypt,
  publicDecrypt,
  publicEncrypt,
  getCipherInfo,
};
