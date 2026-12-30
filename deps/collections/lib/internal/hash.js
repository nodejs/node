'use strict';

// Hashing of keys, for the filters, the sketches and the persistent maps.
//
// Keys are hashed with SipHash-1-3, by buffer.sipHash13() where Node.js has it
// and otherwise by an implementation in JavaScript that returns the same
// hashes. Someone who doesn't know the SipHash key can't choose keys that
// collide.
//
// The functions store the low and the high 32 bits of the hash, as signed
// 32-bit integers, in hashes[0] and hashes[1] instead of returning a bigint,
// so that hashing does not allocate.

const {
  BigInt64Array,
  BigIntPrototypeToString,
  BigUint64Array,
  DataViewPrototypeGetBuffer,
  DataViewPrototypeGetByteLength,
  DataViewPrototypeGetByteOffset,
  Float64Array,
  Int32Array,
  MathImul,
  TypedArrayPrototypeGetBuffer,
  TypedArrayPrototypeGetByteLength,
  TypedArrayPrototypeGetByteOffset,
  TypedArrayPrototypeSlice,
  Uint32Array,
  Uint8Array,
} = require('./primordials');

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
    ERR_OUT_OF_RANGE,
  },
} = require('./errors');
const {
  validateInteger,
  validateObject,
} = require('./validators');
const {
  kEmptyObject,
} = require('./util');
const { sipHash13 } = require('node:buffer');
const {
  isAnyArrayBuffer,
  isArrayBufferView,
  isDataView,
  isTypedArray,
} = require('node:util/types');

const kLittleEndian = new Uint8Array(new Uint32Array([1]).buffer)[0] === 1;

const hash64 = new BigUint64Array(1);
const hashes = new Int32Array(hash64.buffer);

function nativeSipHash(input, key) {
  // Storing the bigint in a typed array lets V8 avoid allocating it.
  hash64[0] = sipHash13(input, key);
  if (!kLittleEndian) {
    const high = hashes[0];
    hashes[0] = hashes[1];
    hashes[1] = high;
  }
}

/**
 * Hashes the WTF-8 encoding of a string, or the bytes of a TypedArray.
 * @type {(input: string|TypedArray, key: Uint8Array) => void}
 */
const sipHash = sipHash13 !== undefined ? nativeSipHash : jsSipHash();

function jsSipHash() {
  const { sipHash } = require('./siphash');
  return (input, key) => sipHash(input, key, hashes);
}

// The 8 bytes that are hashed for numbers and small bigints: the float64 or
// the int64, in little-endian byte order.
const float64 = new Float64Array(1);
const int64 = new BigInt64Array(float64.buffer);
const numberBytes = new Uint8Array(float64.buffer);

function toLittleEndian() {
  for (let i = 0; i < 4; i++) {
    const byte = numberBytes[i];
    numberBytes[i] = numberBytes[7 - i];
    numberBytes[7 - i] = byte;
  }
}

/**
 * Hashes a number. Numbers that are the same by SameValueZero have the same
 * hash.
 * @param {number} number
 * @param {Uint8Array} key
 */
function sipHashNumber(number, key) {
  // Adding 0 turns -0 into 0. NaN can have different bits, so they are set.
  if (number === number) { // eslint-disable-line no-self-compare
    float64[0] = number + 0;
  } else {
    int64[0] = kNaNBits;
  }
  if (!kLittleEndian) toLittleEndian();
  sipHash(numberBytes, key);
}

const kNaNBits = new BigInt64Array(new Uint32Array(
  kLittleEndian ? [0, 0x7ff80000] : [0x7ff80000, 0]).buffer)[0];

/**
 * @param {bigint} bigint
 * @param {Uint8Array} key
 */
function sipHashBigInt(bigint, key) {
  int64[0] = bigint;
  if (int64[0] === bigint) {
    if (!kLittleEndian) toLittleEndian();
    sipHash(numberBytes, key);
  } else {
    // At least 16 digits, so this is never the same as the 8 bytes of an int64.
    sipHash(BigIntPrototypeToString(bigint, 16), key);
  }
}

// ---------------------------------------------------------------------------
// Keys of filters and sketches
//
// The SipHash key of a filter or a sketch is its secret, or its seed followed
// by zeros. Each type of key is hashed with a variant of it, so that 1, 1n, '1'
// and Uint8Array [1] hash differently.

const kSecretLength = 16;

class SipKeys {
  constructor(base, seed) {
    this.string = variant(base, 1);
    this.number = variant(base, 2);
    this.bigint = variant(base, 3);
    this.bytes = variant(base, 4);
    // undefined when there is a secret.
    this.seed = seed;
    // Stored in the serialized form: the seed, or 32 bits that depend on the
    // secret, to detect that another secret is used to deserialize.
    this.tag = seed;
    if (seed === undefined) {
      sipHash('', variant(base, 5));
      this.tag = hashes[0] >>> 0;
    }
  }
}

function variant(base, type) {
  const key = TypedArrayPrototypeSlice(base);
  key[4] ^= type;
  return key;
}

function seedKeys(seed) {
  const base = new Uint8Array(kSecretLength);
  base[0] = seed;
  base[1] = seed >>> 8;
  base[2] = seed >>> 16;
  base[3] = seed >>> 24;
  return new SipKeys(base, seed);
}

// The errors must not contain the secret.
function secretKeys(secret) {
  let bytes;
  if (isAnyArrayBuffer(secret)) {
    bytes = new Uint8Array(secret);
  } else if (isTypedArray(secret)) {
    const length = TypedArrayPrototypeGetByteLength(secret);
    // The constructor throws if the buffer is detached.
    bytes = length === 0 ? new Uint8Array(0) :
      new Uint8Array(TypedArrayPrototypeGetBuffer(secret),
                     TypedArrayPrototypeGetByteOffset(secret), length);
  } else {
    throw new ERR_INVALID_ARG_TYPE(
      'options.secret', ['ArrayBuffer', 'Buffer', 'TypedArray'], secret);
  }
  if (bytes.length !== kSecretLength) {
    throw new ERR_OUT_OF_RANGE('options.secret.byteLength', `${kSecretLength}`,
                               bytes.length);
  }
  return new SipKeys(bytes, undefined);
}

/**
 * Creates the SipHash keys for the options of a filter or a sketch.
 * @param {{ seed?: number, secret?: ArrayBuffer|TypedArray }} options
 * @returns {SipKeys}
 */
function createKeys(options) {
  const { seed, secret } = options;
  if (secret === undefined) {
    if (seed === undefined) return seedKeys(0);
    validateInteger(seed, 'options.seed', 0, 2 ** 32 - 1);
    return seedKeys(seed);
  }
  if (seed !== undefined) {
    throw new ERR_INVALID_ARG_VALUE('options.seed', seed,
                                    'cannot be used with options.secret');
  }
  return secretKeys(secret);
}

/**
 * Creates the SipHash keys for a serialized filter or sketch.
 * @param {Uint8Array} bytes
 * @param {boolean} hasSecret Whether it was created with a secret.
 * @param {number} tag The tag of its keys.
 * @param {{ secret?: ArrayBuffer|TypedArray }} [options]
 * @returns {SipKeys}
 */
function restoreKeys(bytes, hasSecret, tag, options = kEmptyObject) {
  validateObject(options, 'options');
  const { secret } = options;
  if (secret === undefined) {
    if (!hasSecret) return seedKeys(tag);
    throw new ERR_INVALID_ARG_VALUE('bytes', bytes,
                                    'needs the secret it was created with');
  }
  const keys = secretKeys(secret);
  if (!hasSecret) {
    throw new ERR_INVALID_ARG_VALUE('bytes', bytes,
                                    'was not created with a secret');
  }
  if (keys.tag !== tag) {
    throw new ERR_INVALID_ARG_VALUE('bytes', bytes,
                                    'was created with a different secret');
  }
  return keys;
}

/**
 * Whether two filters or sketches hash all keys the same.
 * @param {SipKeys} a
 * @param {SipKeys} b
 * @returns {boolean}
 */
function sameKeys(a, b) {
  if (a.seed !== b.seed) return false;
  for (let i = 0; i < kSecretLength; i++) {
    if (a.string[i] !== b.string[i]) return false;
  }
  return true;
}

/**
 * Returns the options to show in an error, without the secret.
 * @param {object} options
 * @returns {object}
 */
function withoutSecret(options) {
  if (options.secret === undefined) return options;
  return { ...options, secret: '[hidden]' };
}

/**
 * Hashes a key of a filter or a sketch.
 * @param {string|number|bigint|ArrayBufferView} key
 * @param {SipKeys} keys
 */
function hashKey(key, keys) {
  if (typeof key === 'string') {
    sipHash(key, keys.string);
  } else if (typeof key === 'number') {
    sipHashNumber(key, keys.number);
  } else if (typeof key === 'bigint') {
    sipHashBigInt(key, keys.bigint);
  } else if (isArrayBufferView(key)) {
    if (isDataView(key)) {
      key = new Uint8Array(DataViewPrototypeGetBuffer(key),
                           DataViewPrototypeGetByteOffset(key),
                           DataViewPrototypeGetByteLength(key));
    }
    sipHash(key, keys.bytes);
  } else {
    throw new ERR_INVALID_ARG_TYPE(
      'key', ['string', 'number', 'bigint', 'ArrayBufferView'], key);
  }
}

// The finalizer of MurmurHash3, a bijection of the 32-bit integers.
function fmix(h) {
  h ^= h >>> 16;
  h = MathImul(h, 0x85ebca6b);
  h ^= h >>> 13;
  h = MathImul(h, 0xc2b2ae35);
  return h ^ (h >>> 16);
}

module.exports = {
  createKeys,
  fmix,
  hashKey,
  hashes,
  kLittleEndian,
  restoreKeys,
  sameKeys,
  sipHash,
  sipHashBigInt,
  sipHashNumber,
  withoutSecret,
};
