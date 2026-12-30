'use strict';

const {
  DataView,
  DataViewPrototypeGetInt32,
  DataViewPrototypeGetUint32,
  DataViewPrototypeSetInt32,
  DataViewPrototypeSetUint32,
  Int32Array,
  MathCeil,
  MathFloor,
  MathImul,
  MathLog,
  MathMax,
  MathRound,
  NumberIsInteger,
  Symbol,
  TypedArrayPrototypeFill,
  TypedArrayPrototypeGetBuffer,
  TypedArrayPrototypeGetByteLength,
  TypedArrayPrototypeGetByteOffset,
  TypedArrayPrototypeSet,
  TypedArrayPrototypeSubarray,
  Uint8Array,
} = require('./internal/primordials');

const {
  codes: {
    ERR_ILLEGAL_CONSTRUCTOR,
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
    ERR_INVALID_STATE,
    ERR_OUT_OF_RANGE,
  },
} = require('./internal/errors');
const {
  validateInteger,
  validateNumber,
  validateObject,
} = require('./internal/validators');
const {
  customInspectSymbol,
  kEmptyObject,
} = require('./internal/util');
const { isUint8Array } = require('node:util/types');
const {
  setToStringTag,
} = require('./internal/collections');
const {
  createKeys,
  fmix,
  hashKey,
  hashes,
  kLittleEndian,
  restoreKeys,
  sameKeys,
  withoutSecret,
} = require('./internal/hash');

const kTwo32 = 2 ** 32;
const kMaxHashes = 64;

// Serialized filters start with a header:
//   byte 0: 0x4e ('N'), byte 1: the filter type, byte 2: the format version,
//   byte 3: the number of hash functions (0 for a BinaryFuseFilter),
// followed by little-endian uint32 fields that depend on the type. The type is
// a capital letter for a filter with a seed, and a small letter for one with a
// secret, which has a tag that depends on the secret in place of the seed.
const kMagic = 0x4e;
const kVersion = 1;
const kBloomType = 0x42; // 'B'
const kCountingType = 0x43; // 'C'
const kFuseType = 0x46; // 'F'
const kBloomHeaderLength = 12; // + bits, seed
// + size, segmentLength, segmentCount, seed, and the seeds of the construction
const kFuseHeaderLength = 28;
const kSecretFlag = 0x20;

function inspectFilter(name, fields, depth, options, inspect) {
  if (depth < 0) return options.stylize(`[${name}]`, 'special');
  return `${name} ${inspect(fields, options)}`;
}

function newHeader(length, type, hashCount, keys) {
  const bytes = new Uint8Array(length);
  bytes[0] = kMagic;
  bytes[1] = keys.seed === undefined ? type | kSecretFlag : type;
  bytes[2] = kVersion;
  bytes[3] = hashCount;
  return bytes;
}

function dataView(bytes) {
  return new DataView(TypedArrayPrototypeGetBuffer(bytes),
                      TypedArrayPrototypeGetByteOffset(bytes),
                      TypedArrayPrototypeGetByteLength(bytes));
}

function readKeys(bytes, view, offset, options) {
  return restoreKeys(bytes, (bytes[1] & kSecretFlag) !== 0,
                     DataViewPrototypeGetUint32(view, offset, true), options);
}

function invalidBytes(bytes, reason) {
  return new ERR_INVALID_ARG_VALUE('bytes', bytes, reason);
}

function checkHeader(bytes, type, minLength) {
  if (!isUint8Array(bytes)) {
    throw new ERR_INVALID_ARG_TYPE('bytes', 'Uint8Array', bytes);
  }
  if (bytes.length < minLength || bytes[0] !== kMagic ||
      (bytes[1] & ~kSecretFlag) !== type) {
    throw invalidBytes(bytes, 'is not a serialized filter of this type');
  }
  if (bytes[2] !== kVersion) {
    throw invalidBytes(bytes, 'has an unsupported format version');
  }
}

// Validates the sizing options shared by BloomFilter and
// CountingBloomFilter. Either expectedItems (and optionally
// falsePositiveRate) or the explicit cells/hashes pair is given; the
// filter uses `cells` bits or counters, rounded up to a multiple of `align`.
function sizeFilter(options, cellsName, align) {
  validateObject(options, 'options');
  const {
    expectedItems,
    falsePositiveRate,
    hashes: hashCount,
  } = options;
  const cells = options[cellsName];
  const keys = createKeys(options);
  let m;
  let k;
  if (expectedItems !== undefined) {
    if (cells !== undefined || hashCount !== undefined) {
      throw new ERR_INVALID_ARG_VALUE(
        'options', withoutSecret(options),
        `cannot have both expectedItems and ${cellsName} or hashes`);
    }
    validateInteger(expectedItems, 'options.expectedItems', 1);
    const p = falsePositiveRate === undefined ? 0.01 : falsePositiveRate;
    validateNumber(p, 'options.falsePositiveRate');
    if (!(p > 0 && p < 1)) {
      throw new ERR_OUT_OF_RANGE('options.falsePositiveRate', '> 0 and < 1', p);
    }
    // The optimal number of cells and hash functions for n items and a false
    // positive rate p: m = -n ln(p) / ln(2)^2, k = (m / n) ln(2).
    m = MathCeil(-expectedItems * MathLog(p) / (MathLog(2) * MathLog(2)));
    k = MathMax(1, MathRound((m / expectedItems) * MathLog(2)));
    if (k > kMaxHashes) k = kMaxHashes;
  } else if (cells !== undefined) {
    if (falsePositiveRate !== undefined) {
      throw new ERR_INVALID_ARG_VALUE(
        'options', withoutSecret(options),
        `cannot have both ${cellsName} and falsePositiveRate`);
    }
    validateInteger(cells, `options.${cellsName}`, 1, kTwo32);
    validateInteger(hashCount, 'options.hashes', 1, kMaxHashes);
    m = cells;
    k = hashCount;
  } else {
    throw new ERR_INVALID_ARG_VALUE(
      'options', withoutSecret(options),
      `must have expectedItems or ${cellsName}`);
  }
  m = MathCeil(m / align) * align;
  if (m > kTwo32) {
    throw new ERR_INVALID_ARG_VALUE(
      'options', withoutSecret(options),
      `needs more than 2 ** 32 ${cellsName}`);
  }
  return { m, k, keys };
}

// The probes for a key are the sequence g(0) = h1, g(i + 1) = g(i) + d(i),
// where d(0) = h2 and d(i + 1) = d(i) * kStep (mod 2 ** 32), mapped to [0, m)
// by multiplying by m / 2 ** 32, which keeps the high bits and needs no
// division. The result is always < m (the rounding error is far smaller than
// the gap to m). h2 is made odd so that no d(i) is ever zero.
//
// With a constant step, as in Kirsch-Mitzenmacher double hashing
// (g(i) = h1 + i * h2), all the probes of a key whose h2 is close to a
// multiple of 2 ** 32 are the same bit, and those of a key whose h2 is close
// to a simple fraction of it share a few bits. In a small filter that happens
// often enough to dominate a low false positive rate: it was hundreds of times
// too high for 10 items and a rate of 1e-6.
const kStep = 0x2c9277b5;

// Accessors for the private state of each class, set in their static blocks.
let bloomState;
let countingState;

/**
 * A Bloom filter: a set of keys that can report false positives, at a rate
 * that depends on its size, but no false negatives. Keys are strings,
 * numbers, bigints or ArrayBufferViews (by their bytes).
 */
class BloomFilter {
  #words;
  #bits = 0;
  #scale = 0;
  #hashes = 0;
  #keys;

  /**
   * @param {{
   *   expectedItems?: number,
   *   falsePositiveRate?: number,
   *   bits?: number,
   *   hashes?: number,
   *   seed?: number,
   *   secret?: ArrayBuffer|TypedArray,
   * }} options
   */
  constructor(options) {
    const { m, k, keys } = sizeFilter(options, 'bits', 32);
    this.#init(m, k, keys, new Int32Array(m / 32));
  }

  #init(bits, hashCount, keys, words) {
    this.#bits = bits;
    this.#scale = bits / kTwo32;
    this.#hashes = hashCount;
    this.#keys = keys;
    this.#words = words;
  }

  /**
   * The number of bits.
   * @type {number}
   */
  get bits() {
    return this.#bits;
  }

  /**
   * The number of hash functions, which is the number of bits set per key.
   * @type {number}
   */
  get hashes() {
    return this.#hashes;
  }

  /**
   * The seed, or undefined for a filter with a secret.
   * @type {number | undefined}
   */
  get seed() {
    return this.#keys.seed;
  }

  /**
   * Adds a key.
   * @param {string|number|bigint|ArrayBufferView} key
   * @returns {BloomFilter} The filter.
   */
  add(key) {
    hashKey(key, this.#keys);
    const h1 = hashes[0];
    const h2 = hashes[1] | 1;
    const words = this.#words;
    const scale = this.#scale;
    let probe = h1;
    let step = h2;
    for (let i = 0, k = this.#hashes; i < k; i++) {
      const index = MathFloor((probe >>> 0) * scale);
      probe = (probe + step) | 0;
      step = MathImul(step, kStep);
      words[index >>> 5] |= 1 << (index & 31);
    }
    return this;
  }

  /**
   * @param {string|number|bigint|ArrayBufferView} key
   * @returns {boolean} false when the key was definitely not added, and true
   *   when it probably was.
   */
  has(key) {
    hashKey(key, this.#keys);
    const h1 = hashes[0];
    const h2 = hashes[1] | 1;
    const words = this.#words;
    const scale = this.#scale;
    let probe = h1;
    let step = h2;
    for (let i = 0, k = this.#hashes; i < k; i++) {
      const index = MathFloor((probe >>> 0) * scale);
      probe = (probe + step) | 0;
      step = MathImul(step, kStep);
      if ((words[index >>> 5] & (1 << (index & 31))) === 0) return false;
    }
    return true;
  }

  /** Removes all keys. */
  clear() {
    TypedArrayPrototypeFill(this.#words, 0);
  }

  /**
   * Estimates the number of distinct keys that have been added, from the
   * number of bits that are set: n = -(m / k) ln(1 - X / m).
   * @returns {number} The estimate, or Infinity when every bit is set.
   */
  estimateSize() {
    const words = this.#words;
    let set = 0;
    for (let i = 0; i < words.length; i++) {
      let x = words[i];
      x -= (x >>> 1) & 0x55555555;
      x = (x & 0x33333333) + ((x >>> 2) & 0x33333333);
      x = (x + (x >>> 4)) & 0x0f0f0f0f;
      set += MathImul(x, 0x01010101) >>> 24;
    }
    if (set === 0) return 0;
    const m = this.#bits;
    return MathRound(-(m / this.#hashes) * MathLog(1 - set / m));
  }

  /**
   * Adds the keys of another filter with the same bits, hashes and seed or
   * secret.
   * Afterwards the filter is the same as one that had all the keys of both
   * filters added.
   * @param {BloomFilter} other
   * @returns {BloomFilter} The filter.
   */
  merge(other) {
    if (typeof other !== 'object' || other === null || !(#words in other)) {
      throw new ERR_INVALID_ARG_TYPE('other', 'BloomFilter', other);
    }
    if (other.#bits !== this.#bits || other.#hashes !== this.#hashes ||
        !sameKeys(other.#keys, this.#keys)) {
      throw new ERR_INVALID_ARG_VALUE(
        'other', other, 'must have the same bits, hashes and seed or secret');
    }
    const words = this.#words;
    const from = other.#words;
    for (let i = 0; i < words.length; i++) words[i] |= from[i];
    return this;
  }

  /**
   * Serializes the filter, for example to send it to a worker or to store
   * it.
   * @returns {Uint8Array}
   */
  toUint8Array() {
    const words = this.#words;
    const bytes = newHeader(kBloomHeaderLength + words.length * 4,
                            kBloomType, this.#hashes, this.#keys);
    const view = dataView(bytes);
    // The number of bits is a multiple of 32, up to 2 ** 32: store bits / 32.
    DataViewPrototypeSetUint32(view, 4, words.length, true);
    DataViewPrototypeSetUint32(view, 8, this.#keys.tag, true);
    if (kLittleEndian) {
      TypedArrayPrototypeSet(
        bytes,
        new Uint8Array(TypedArrayPrototypeGetBuffer(words)),
        kBloomHeaderLength);
    } else {
      for (let i = 0; i < words.length; i++) {
        DataViewPrototypeSetInt32(view, kBloomHeaderLength + i * 4, words[i],
                                  true);
      }
    }
    return bytes;
  }

  /**
   * Creates a filter from the result of toUint8Array().
   * @param {Uint8Array} bytes
   * @param {{ secret?: ArrayBuffer|TypedArray }} [options] The secret of the
   *   filter, if it has one.
   * @returns {BloomFilter}
   */
  static fromUint8Array(bytes, options) {
    checkHeader(bytes, kBloomType, kBloomHeaderLength);
    const view = dataView(bytes);
    const length = DataViewPrototypeGetUint32(view, 4, true);
    const hashCount = bytes[3];
    if (length === 0 || length > kTwo32 / 32 || hashCount === 0 ||
        hashCount > kMaxHashes ||
        bytes.length !== kBloomHeaderLength + length * 4) {
      throw invalidBytes(bytes, 'is not a valid serialized BloomFilter');
    }
    const words = new Int32Array(length);
    if (kLittleEndian) {
      TypedArrayPrototypeSet(new Uint8Array(TypedArrayPrototypeGetBuffer(words)),
                             TypedArrayPrototypeSubarray(bytes,
                                                         kBloomHeaderLength));
    } else {
      for (let i = 0; i < length; i++) {
        words[i] = DataViewPrototypeGetInt32(view, kBloomHeaderLength + i * 4,
                                             true);
      }
    }
    const filter = new BloomFilter({ bits: 32, hashes: 1 });
    bloomState.init(filter, length * 32, hashCount,
                    readKeys(bytes, view, 8, options), words);
    return filter;
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectFilter('BloomFilter', {
      bits: this.#bits,
      hashes: this.#hashes,
    }, depth, options, inspect);
  }

  static {
    // Not __proto__: null, which would put the object in dictionary mode,
    // where V8 cannot inline the accessors.
    bloomState = {
      init: (filter, bits, hashCount, keys, words) =>
        filter.#init(bits, hashCount, keys, words),
    };
  }
}

setToStringTag(BloomFilter, 'BloomFilter');

/**
 * A Bloom filter with a 4-bit counter in place of each bit, so that keys can
 * be deleted. A counter that reaches 15 stays at 15.
 */
class CountingBloomFilter {
  // Two counters per byte: counter i is in the low nibble of byte i >>> 1
  // when i is even and in the high nibble when it is odd.
  #counts;
  #counters = 0;
  #scale = 0;
  #hashes = 0;
  #keys;

  /**
   * @param {{
   *   expectedItems?: number,
   *   falsePositiveRate?: number,
   *   counters?: number,
   *   hashes?: number,
   *   seed?: number,
   *   secret?: ArrayBuffer|TypedArray,
   * }} options
   */
  constructor(options) {
    const { m, k, keys } = sizeFilter(options, 'counters', 2);
    this.#init(m, k, keys, new Uint8Array(m / 2));
  }

  #init(counters, hashCount, keys, counts) {
    this.#counters = counters;
    this.#scale = counters / kTwo32;
    this.#hashes = hashCount;
    this.#keys = keys;
    this.#counts = counts;
  }

  /**
   * The number of counters.
   * @type {number}
   */
  get counters() {
    return this.#counters;
  }

  /** @type {number} */
  get hashes() {
    return this.#hashes;
  }

  /**
   * The seed, or undefined for a filter with a secret.
   * @type {number | undefined}
   */
  get seed() {
    return this.#keys.seed;
  }

  /**
   * Adds a key.
   * @param {string|number|bigint|ArrayBufferView} key
   * @returns {CountingBloomFilter} The filter.
   */
  add(key) {
    hashKey(key, this.#keys);
    const h1 = hashes[0];
    const h2 = hashes[1] | 1;
    const counts = this.#counts;
    const scale = this.#scale;
    let probe = h1;
    let step = h2;
    for (let i = 0, k = this.#hashes; i < k; i++) {
      const index = MathFloor((probe >>> 0) * scale);
      probe = (probe + step) | 0;
      step = MathImul(step, kStep);
      const byte = index >>> 1;
      const shift = (index & 1) << 2;
      if (((counts[byte] >>> shift) & 15) !== 15) counts[byte] += 1 << shift;
    }
    return this;
  }

  /**
   * @param {string|number|bigint|ArrayBufferView} key
   * @returns {boolean} false when the key is definitely not in the filter,
   *   and true when it probably is.
   */
  has(key) {
    hashKey(key, this.#keys);
    return this.#hasHashed(hashes[0], hashes[1] | 1);
  }

  #hasHashed(h1, h2) {
    const counts = this.#counts;
    const scale = this.#scale;
    let probe = h1;
    let step = h2;
    for (let i = 0, k = this.#hashes; i < k; i++) {
      const index = MathFloor((probe >>> 0) * scale);
      probe = (probe + step) | 0;
      step = MathImul(step, kStep);
      if (((counts[index >>> 1] >>> ((index & 1) << 2)) & 15) === 0) {
        return false;
      }
    }
    return true;
  }

  /**
   * Removes a key. Only delete keys that were added: deleting a key that was
   * not added, but that the filter reports as a false positive, can make
   * the filter report false negatives for other keys.
   * @param {string|number|bigint|ArrayBufferView} key
   * @returns {boolean} false when the key was definitely not in the filter,
   *   in which case nothing changes.
   */
  delete(key) {
    hashKey(key, this.#keys);
    const h1 = hashes[0];
    const h2 = hashes[1] | 1;
    if (!this.#hasHashed(h1, h2)) return false;
    const counts = this.#counts;
    const scale = this.#scale;
    let probe = h1;
    let step = h2;
    for (let i = 0, k = this.#hashes; i < k; i++) {
      const index = MathFloor((probe >>> 0) * scale);
      probe = (probe + step) | 0;
      step = MathImul(step, kStep);
      const byte = index >>> 1;
      const shift = (index & 1) << 2;
      const count = (counts[byte] >>> shift) & 15;
      // A saturated counter no longer knows its count, so it stays. A
      // counter can already be 0 when two probes of this key share it.
      if (count !== 15 && count !== 0) counts[byte] -= 1 << shift;
    }
    return true;
  }

  /** Removes all keys. */
  clear() {
    TypedArrayPrototypeFill(this.#counts, 0);
  }

  /**
   * Adds the counts of another filter with the same counters, hashes and
   * seed or secret. Counters saturate at 15.
   * @param {CountingBloomFilter} other
   * @returns {CountingBloomFilter} The filter.
   */
  merge(other) {
    if (typeof other !== 'object' || other === null || !(#counts in other)) {
      throw new ERR_INVALID_ARG_TYPE('other', 'CountingBloomFilter', other);
    }
    if (other.#counters !== this.#counters ||
        other.#hashes !== this.#hashes ||
        !sameKeys(other.#keys, this.#keys)) {
      throw new ERR_INVALID_ARG_VALUE(
        'other', other,
        'must have the same counters, hashes and seed or secret');
    }
    const counts = this.#counts;
    const from = other.#counts;
    for (let i = 0; i < counts.length; i++) {
      const a = counts[i];
      const b = from[i];
      if (b === 0) continue;
      let low = (a & 15) + (b & 15);
      let high = (a >>> 4) + (b >>> 4);
      if (low > 15) low = 15;
      if (high > 15) high = 15;
      counts[i] = low | (high << 4);
    }
    return this;
  }

  /**
   * Serializes the filter.
   * @returns {Uint8Array}
   */
  toUint8Array() {
    const counts = this.#counts;
    const bytes = newHeader(kBloomHeaderLength + counts.length,
                            kCountingType, this.#hashes, this.#keys);
    const view = dataView(bytes);
    // The number of counters is even, up to 2 ** 32: store counters / 2.
    DataViewPrototypeSetUint32(view, 4, counts.length, true);
    DataViewPrototypeSetUint32(view, 8, this.#keys.tag, true);
    TypedArrayPrototypeSet(bytes, counts, kBloomHeaderLength);
    return bytes;
  }

  /**
   * Creates a filter from the result of toUint8Array().
   * @param {Uint8Array} bytes
   * @param {{ secret?: ArrayBuffer|TypedArray }} [options] The secret of the
   *   filter, if it has one.
   * @returns {CountingBloomFilter}
   */
  static fromUint8Array(bytes, options) {
    checkHeader(bytes, kCountingType, kBloomHeaderLength);
    const view = dataView(bytes);
    const length = DataViewPrototypeGetUint32(view, 4, true);
    const hashCount = bytes[3];
    if (length === 0 || length > kTwo32 / 2 || hashCount === 0 ||
        hashCount > kMaxHashes ||
        bytes.length !== kBloomHeaderLength + length) {
      throw invalidBytes(bytes,
                         'is not a valid serialized CountingBloomFilter');
    }
    const filter = new CountingBloomFilter({ counters: 2, hashes: 1 });
    const counts = new Uint8Array(length);
    TypedArrayPrototypeSet(counts,
                           TypedArrayPrototypeSubarray(bytes,
                                                       kBloomHeaderLength));
    countingState.init(filter, length * 2, hashCount,
                       readKeys(bytes, view, 8, options), counts);
    return filter;
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectFilter('CountingBloomFilter', {
      counters: this.#counters,
      hashes: this.#hashes,
    }, depth, options, inspect);
  }

  static {
    // Not __proto__: null, which would put the object in dictionary mode,
    // where V8 cannot inline the accessors.
    countingState = {
      init: (filter, counters, hashCount, keys, counts) =>
        filter.#init(counters, hashCount, keys, counts),
    };
  }
}

setToStringTag(CountingBloomFilter, 'CountingBloomFilter');

// Binary fuse filters (Graf and Lemire, "Binary Fuse Filters: Fast and
// Smaller Than Xor Filters", 2022), with 8-bit fingerprints and three hash
// functions. The parameters and the construction follow the reference
// implementation (github.com/FastFilter/xor_singleheader).
//
// Each key has a 64-bit hash (two 32-bit halves from hashKey()).
// For each construction attempt, the filter mixes it with two 32-bit seeds
// into x and y, from which come three positions, one in each of three
// consecutive segments, and an 8-bit fingerprint:
//   h0 = floor(x * segmentCount * segmentLength / 2 ** 32)
//   h1 = (h0 + segmentLength) ^ (y & mask)
//   h2 = (h0 + 2 * segmentLength) ^ (fmix(x ^ y ^ kZSalt) & mask)
//   fingerprint = y >>> 24
// Construction peels keys off positions that only one key maps to and then
// assigns fingerprints in reverse, so that for each key the XOR of the bytes
// at its three positions is its fingerprint. A key that was not added
// matches with a probability of 1/256.

const kMaxSegmentLength = 262144;
const kMaxAttempts = 100;
const kZSalt = 0x7feb352d;
const kToken = Symbol('kToken');

function fuseParameters(size) {
  let segmentLength = size === 0 ? 4 :
    1 << MathFloor(MathLog(size) / MathLog(3.33) + 2.25);
  if (segmentLength > kMaxSegmentLength) segmentLength = kMaxSegmentLength;
  const sizeFactor = size <= 1 ? 0 :
    MathMax(1.125, 0.875 + 0.25 * MathLog(1e6) / MathLog(size));
  const capacity = size <= 1 ? 0 : MathRound(size * sizeFactor);
  let segmentCount = MathCeil(capacity / segmentLength) - 2;
  if (segmentCount < 1) segmentCount = 1;
  return { segmentLength, segmentCount };
}

// Removes keys with the same 64-bit hash, in place, and returns the new
// number of keys.
function removeDuplicates(a, b, size) {
  let tableSize = 2;
  while (tableSize < size * 2) tableSize *= 2;
  const table = new Int32Array(tableSize);
  const mask = tableSize - 1;
  let unique = 0;
  for (let i = 0; i < size; i++) {
    const ai = a[i];
    const bi = b[i];
    let slot = (ai ^ MathImul(bi, 0x9e3779b1)) & mask;
    let duplicate = false;
    for (;;) {
      const entry = table[slot];
      if (entry === 0) break;
      if (a[entry - 1] === ai && b[entry - 1] === bi) {
        duplicate = true;
        break;
      }
      slot = (slot + 1) & mask;
    }
    if (!duplicate) {
      a[unique] = ai;
      b[unique] = bi;
      table[slot] = ++unique;
    }
  }
  return unique;
}

function nextSeed(state) {
  let z = state;
  z = MathImul(z ^ (z >>> 16), 0x85ebca6b);
  z = MathImul(z ^ (z >>> 13), 0xc2b2ae35);
  return z ^ (z >>> 16);
}

/**
 * An immutable set of keys that, like a Bloom filter, can report false
 * positives but no false negatives. It takes about 9 bits per key, with a
 * false positive rate of about 0.39%, and a lookup reads three bytes.
 */
class BinaryFuseFilter {
  #fingerprints;
  #size = 0;
  #segmentLength = 0;
  #segmentCount = 0;
  #scale = 0;
  #keys;
  #seed1 = 0;
  #seed2 = 0;

  constructor(token, fingerprints, size, segmentLength, segmentCount, keys,
              seed1, seed2) {
    if (token !== kToken) throw new ERR_ILLEGAL_CONSTRUCTOR();
    this.#fingerprints = fingerprints;
    this.#size = size;
    this.#segmentLength = segmentLength;
    this.#segmentCount = segmentCount;
    this.#scale = segmentCount * segmentLength / kTwo32;
    this.#keys = keys;
    this.#seed1 = seed1;
    this.#seed2 = seed2;
  }

  /**
   * Builds a filter that holds the keys of an iterable. Duplicate keys are
   * allowed.
   * @param {Iterable<string|number|bigint|ArrayBufferView>} iterable
   * @param {{ seed?: number, secret?: ArrayBuffer|TypedArray }} [options]
   * @returns {BinaryFuseFilter}
   */
  static from(iterable, options = kEmptyObject) {
    validateObject(options, 'options');
    const keys = createKeys(options);
    let a = new Int32Array(64);
    let b = new Int32Array(64);
    let size = 0;
    for (const key of iterable) {
      hashKey(key, keys);
      if (size === a.length) {
        const grownA = new Int32Array(size * 2);
        const grownB = new Int32Array(size * 2);
        TypedArrayPrototypeSet(grownA, a);
        TypedArrayPrototypeSet(grownB, b);
        a = grownA;
        b = grownB;
      }
      a[size] = hashes[0];
      b[size] = hashes[1];
      size++;
    }
    return build(a, b, size, keys);
  }

  /**
   * The number of distinct keys.
   * @type {number}
   */
  get size() {
    return this.#size;
  }

  /**
   * The seed, or undefined for a filter with a secret.
   * @type {number | undefined}
   */
  get seed() {
    return this.#keys.seed;
  }

  /**
   * @param {string|number|bigint|ArrayBufferView} key
   * @returns {boolean} false when the key is definitely not in the filter,
   *   and true when it probably is.
   */
  has(key) {
    hashKey(key, this.#keys);
    if (this.#size === 0) return false;
    const x = fmix(hashes[0] ^ this.#seed1);
    const y = fmix(((hashes[1] ^ this.#seed2) + x) | 0);
    const length = this.#segmentLength;
    const mask = length - 1;
    const h0 = MathFloor((x >>> 0) * this.#scale);
    const h1 = (h0 + length) ^ (y & mask);
    const h2 = (h0 + 2 * length) ^ (fmix(x ^ y ^ kZSalt) & mask);
    const fingerprints = this.#fingerprints;
    return (y >>> 24) ===
      (fingerprints[h0] ^ fingerprints[h1] ^ fingerprints[h2]);
  }

  /**
   * Serializes the filter.
   * @returns {Uint8Array}
   */
  toUint8Array() {
    const fingerprints = this.#fingerprints;
    const bytes = newHeader(kFuseHeaderLength + fingerprints.length,
                            kFuseType, 0, this.#keys);
    const view = dataView(bytes);
    DataViewPrototypeSetUint32(view, 4, this.#size, true);
    DataViewPrototypeSetUint32(view, 8, this.#segmentLength, true);
    DataViewPrototypeSetUint32(view, 12, this.#segmentCount, true);
    DataViewPrototypeSetUint32(view, 16, this.#keys.tag, true);
    DataViewPrototypeSetInt32(view, 20, this.#seed1, true);
    DataViewPrototypeSetInt32(view, 24, this.#seed2, true);
    TypedArrayPrototypeSet(bytes, fingerprints, kFuseHeaderLength);
    return bytes;
  }

  /**
   * Creates a filter from the result of toUint8Array().
   * @param {Uint8Array} bytes
   * @param {{ secret?: ArrayBuffer|TypedArray }} [options] The secret of the
   *   filter, if it has one.
   * @returns {BinaryFuseFilter}
   */
  static fromUint8Array(bytes, options) {
    checkHeader(bytes, kFuseType, kFuseHeaderLength);
    const view = dataView(bytes);
    const size = DataViewPrototypeGetUint32(view, 4, true);
    const segmentLength = DataViewPrototypeGetUint32(view, 8, true);
    const segmentCount = DataViewPrototypeGetUint32(view, 12, true);
    const length = (segmentCount + 2) * segmentLength;
    if (segmentLength < 4 || segmentLength > kMaxSegmentLength ||
        (segmentLength & (segmentLength - 1)) !== 0 || segmentCount < 1 ||
        !NumberIsInteger(length) ||
        bytes.length !== kFuseHeaderLength + length) {
      throw invalidBytes(bytes, 'is not a valid serialized BinaryFuseFilter');
    }
    const fingerprints = new Uint8Array(length);
    TypedArrayPrototypeSet(fingerprints,
                           TypedArrayPrototypeSubarray(bytes,
                                                       kFuseHeaderLength));
    return new BinaryFuseFilter(kToken, fingerprints, size, segmentLength,
                                segmentCount,
                                readKeys(bytes, view, 16, options),
                                DataViewPrototypeGetInt32(view, 20, true),
                                DataViewPrototypeGetInt32(view, 24, true));
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectFilter('BinaryFuseFilter', {
      size: this.#size,
    }, depth, options, inspect);
  }
}

setToStringTag(BinaryFuseFilter, 'BinaryFuseFilter');

function build(a, b, size, keys) {
  let { segmentLength, segmentCount } = fuseParameters(size);
  let rng = 0x726b2b9d;
  let deduplicated = false;
  for (let attempt = 0; ; attempt++) {
    if (attempt === kMaxAttempts) {
      throw new ERR_INVALID_STATE('Could not build the BinaryFuseFilter');
    }
    const seed1 = nextSeed(rng = (rng + 0x9e3779b9) | 0);
    const seed2 = nextSeed(rng = (rng + 0x9e3779b9) | 0);
    const fingerprints = peel(a, b, size, segmentLength, segmentCount, seed1,
                              seed2);
    if (fingerprints !== null) {
      return new BinaryFuseFilter(kToken, fingerprints, size, segmentLength,
                                  segmentCount, keys, seed1, seed2);
    }
    // Keys with the same hash can never be peeled, so remove duplicates
    // after the first failure.
    if (!deduplicated) {
      deduplicated = true;
      const unique = removeDuplicates(a, b, size);
      if (unique !== size) {
        size = unique;
        ({ segmentLength, segmentCount } = fuseParameters(size));
      }
    }
  }
}

// One construction attempt. Returns the fingerprints, or null on failure.
function peel(a, b, size, segmentLength, segmentCount, seed1, seed2) {
  const length = (segmentCount + 2) * segmentLength;
  const fingerprints = new Uint8Array(length);
  if (size === 0) return fingerprints;
  const mask = segmentLength - 1;
  const scale = segmentCount * segmentLength / kTwo32;
  // For each position, the number of keys that map to it and the XOR of
  // their indices, so that the key of a position with one key is known.
  const counts = new Int32Array(length);
  const xors = new Int32Array(length);
  const positions = new Int32Array(size * 3);
  const keyFingerprints = new Uint8Array(size);
  for (let i = 0, p = 0; i < size; i++, p += 3) {
    const x = fmix(a[i] ^ seed1);
    const y = fmix(((b[i] ^ seed2) + x) | 0);
    const h0 = MathFloor((x >>> 0) * scale);
    const h1 = (h0 + segmentLength) ^ (y & mask);
    const h2 = (h0 + 2 * segmentLength) ^ (fmix(x ^ y ^ kZSalt) & mask);
    positions[p] = h0;
    positions[p + 1] = h1;
    positions[p + 2] = h2;
    keyFingerprints[i] = y >>> 24;
    counts[h0]++;
    xors[h0] ^= i;
    counts[h1]++;
    xors[h1] ^= i;
    counts[h2]++;
    xors[h2] ^= i;
  }
  // Peel: repeatedly take a position with one key, and remove that key from
  // its other positions. The three positions of a key are always in
  // different segments, so they are distinct.
  const queue = new Int32Array(length);
  let queued = 0;
  for (let i = 0; i < length; i++) {
    if (counts[i] === 1) queue[queued++] = i;
  }
  const stackKeys = new Int32Array(size);
  const stackPositions = new Int32Array(size);
  let peeled = 0;
  while (queued > 0) {
    const position = queue[--queued];
    if (counts[position] !== 1) continue;
    const key = xors[position];
    stackKeys[peeled] = key;
    stackPositions[peeled] = position;
    peeled++;
    for (let p = key * 3, end = p + 3; p < end; p++) {
      const other = positions[p];
      const count = --counts[other];
      xors[other] ^= key;
      if (count === 1) queue[queued++] = other;
    }
  }
  if (peeled !== size) return null;
  // Assign in reverse peeling order. The byte at the position a key was
  // peeled from is still 0, and no later assignment changes the other two.
  for (let i = size - 1; i >= 0; i--) {
    const p = stackKeys[i] * 3;
    fingerprints[stackPositions[i]] =
      keyFingerprints[stackKeys[i]] ^ fingerprints[positions[p]] ^
      fingerprints[positions[p + 1]] ^ fingerprints[positions[p + 2]];
  }
  return fingerprints;
}

module.exports = {
  BinaryFuseFilter,
  BloomFilter,
  CountingBloomFilter,
};
