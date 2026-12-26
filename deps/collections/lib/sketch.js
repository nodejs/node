'use strict';

const {
  ArrayPrototypePush,
  BigUint64Array,
  DataView,
  DataViewPrototypeGetFloat64,
  DataViewPrototypeGetUint32,
  DataViewPrototypeSetFloat64,
  DataViewPrototypeSetUint32,
  Float64Array,
  MathCeil,
  MathClz32,
  MathE,
  MathFloor,
  MathImul,
  MathLog,
  MathMax,
  MathMin,
  MathRound,
  MathSqrt,
  SafeMap,
  TypedArrayPrototypeFill,
  TypedArrayPrototypeGetBuffer,
  TypedArrayPrototypeGetByteLength,
  TypedArrayPrototypeGetByteOffset,
  TypedArrayPrototypeSet,
  TypedArrayPrototypeSort,
  TypedArrayPrototypeSubarray,
  Uint32Array,
  Uint8Array,
} = require('./internal/primordials');

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
    ERR_OUT_OF_RANGE,
  },
} = require('./internal/errors');
const {
  validateInteger,
  validateNumber,
  validateObject,
  validateOneOf,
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
  hashKey,
  hashes,
  kLittleEndian,
  restoreKeys,
  sameKeys,
  withoutSecret,
} = require('./internal/hash');

const kTwo32 = 2 ** 32;

// Serialized sketches start with a header:
//   byte 0: 0x4e ('N'), byte 1: the sketch type, byte 2: the format version,
//   byte 3: a type-specific byte,
// followed by little-endian fields that depend on the type. The type is a
// capital letter for a sketch with a seed, and a small letter for one with a
// secret, which has a tag that depends on the secret in place of the seed.
const kMagic = 0x4e;
const kVersion = 1;
const kHyperLogLogType = 0x48; // 'H'
const kCountMinType = 0x4d; // 'M'
const kProgressiveType = 0x50; // 'P'
const kHyperLogLogHeaderLength = 8; // + seed
const kCountMinHeaderLength = 24; // + width, depth, seed, total
const kProgressiveHeaderLength = 16; // + seed, number of hashes, capacity
const kSecretFlag = 0x20;

function inspectSketch(name, fields, depth, options, inspect) {
  if (depth < 0) return options.stylize(`[${name}]`, 'special');
  return `${name} ${inspect(fields, options)}`;
}

function newHeader(length, type, extra, keys) {
  const bytes = new Uint8Array(length);
  bytes[0] = kMagic;
  bytes[1] = keys.seed === undefined ? type | kSecretFlag : type;
  bytes[2] = kVersion;
  bytes[3] = extra;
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
    throw invalidBytes(bytes, 'is not a serialized sketch of this type');
  }
  if (bytes[2] !== kVersion) {
    throw invalidBytes(bytes, 'has an unsupported format version');
  }
}

// The estimator of Otmar Ertl, "New cardinality estimation algorithms for
// HyperLogLog sketches" (2017), section 4 ("improved raw estimator"). It is
// accurate over the whole range of cardinalities without the empirical bias
// tables of HyperLogLog++ or a switch to linear counting.
function sigma(x) {
  if (x === 1) return Infinity;
  let y = 1;
  let z = x;
  let previous;
  do {
    x *= x;
    previous = z;
    z += x * y;
    y += y;
  } while (z !== previous);
  return z;
}

function tau(x) {
  if (x === 0 || x === 1) return 0;
  let y = 1;
  let z = 1 - x;
  let previous;
  do {
    x = MathSqrt(x);
    previous = z;
    y *= 0.5;
    z -= (1 - x) * (1 - x) * y;
  } while (z !== previous);
  return z / 3;
}

const kAlphaInfinity = 0.5 / MathLog(2);

// Returns the registers of a sketch with the same keys and a lower precision.
// The leading `precision` bits of a hash are the index of its register, so the
// registers that share the leading `to` bits are adjacent, and become one. The
// `dropped` other bits of the index are then the first ones examined for the
// rank: unless they are all 0, the first 1 bit is among them.
function reduceRegisters(registers, precision, to) {
  const dropped = precision - to;
  const group = 1 << dropped;
  const reduced = new Uint8Array(1 << to);
  for (let i = 0; i < reduced.length; i++) {
    const start = i << dropped;
    let max = registers[start] === 0 ? 0 : registers[start] + dropped;
    for (let bits = 1; bits < group; bits++) {
      if (registers[start + bits] !== 0) {
        const rank = MathClz32(bits) - (32 - dropped) + 1;
        if (rank > max) max = rank;
      }
    }
    reduced[i] = max;
  }
  return reduced;
}

/**
 * A HyperLogLog sketch, which estimates the number of distinct keys added to
 * it in a fixed amount of memory: 2 ** precision bytes, with a relative
 * standard error of about 1.04 / sqrt(2 ** precision).
 */
class HyperLogLog {
  #registers;
  #precision = 0;
  #keys;

  /**
   * @param {{
   *   precision?: number,
   *   seed?: number,
   *   secret?: ArrayBuffer|TypedArray,
   * }} [options]
   */
  constructor(options = kEmptyObject) {
    validateObject(options, 'options');
    const { precision = 14 } = options;
    validateInteger(precision, 'options.precision', 4, 18);
    this.#keys = createKeys(options);
    this.#precision = precision;
    this.#registers = new Uint8Array(1 << precision);
  }

  /** @type {number} */
  get precision() {
    return this.#precision;
  }

  /**
   * The seed, or undefined for a sketch with a secret.
   * @type {number | undefined}
   */
  get seed() {
    return this.#keys.seed;
  }

  /**
   * Adds a key.
   * @param {string|number|bigint|ArrayBufferView} key
   * @returns {HyperLogLog} The sketch.
   */
  add(key) {
    hashKey(key, this.#keys);
    const h1 = hashes[0];
    const p = this.#precision;
    // The first p bits of the 64-bit hash select a register; the register
    // keeps the largest position of the first 1 bit in the other 64 - p.
    const index = h1 >>> (32 - p);
    const rest = h1 << p;
    const rank = rest !== 0 ? MathClz32(rest) + 1 :
      33 - p + MathClz32(hashes[1]);
    const registers = this.#registers;
    if (rank > registers[index]) registers[index] = rank;
    return this;
  }

  /**
   * Estimates the number of distinct keys that have been added.
   * @returns {number}
   */
  count() {
    const registers = this.#registers;
    const m = registers.length;
    const q = 64 - this.#precision;
    const histogram = new Float64Array(q + 2);
    for (let i = 0; i < m; i++) histogram[registers[i]]++;
    let z = m * tau((m - histogram[q + 1]) / m);
    for (let k = q; k >= 1; k--) z = 0.5 * (z + histogram[k]);
    z += m * sigma(histogram[0] / m);
    return MathRound(kAlphaInfinity * m * m / z);
  }

  /** Removes all keys. */
  clear() {
    TypedArrayPrototypeFill(this.#registers, 0);
  }

  /**
   * Adds the keys of another sketch with the same precision and seed or
   * secret. Afterwards the sketch is the same as one that had all the keys of
   * both sketches added.
   * @param {HyperLogLog} other
   * @returns {HyperLogLog} The sketch.
   */
  merge(other) {
    if (typeof other !== 'object' || other === null ||
        !(#registers in other)) {
      throw new ERR_INVALID_ARG_TYPE('other', 'HyperLogLog', other);
    }
    if (other.#precision !== this.#precision ||
        !sameKeys(other.#keys, this.#keys)) {
      throw new ERR_INVALID_ARG_VALUE(
        'other', other, 'must have the same precision and seed or secret');
    }
    const registers = this.#registers;
    const from = other.#registers;
    for (let i = 0; i < registers.length; i++) {
      if (from[i] > registers[i]) registers[i] = from[i];
    }
    return this;
  }

  /**
   * Returns a smaller sketch, which is the same as one with a lower precision
   * that had all the keys of this sketch added.
   * @param {number} precision
   * @returns {HyperLogLog}
   */
  reduce(precision) {
    validateInteger(precision, 'precision', 4, this.#precision);
    const sketch = new HyperLogLog({ precision });
    sketch.#keys = this.#keys;
    sketch.#registers =
      reduceRegisters(this.#registers, this.#precision, precision);
    return sketch;
  }

  /**
   * Serializes the sketch.
   * @returns {Uint8Array}
   */
  toUint8Array() {
    const registers = this.#registers;
    const bytes = newHeader(kHyperLogLogHeaderLength + registers.length,
                            kHyperLogLogType, this.#precision, this.#keys);
    DataViewPrototypeSetUint32(dataView(bytes), 4, this.#keys.tag, true);
    TypedArrayPrototypeSet(bytes, registers, kHyperLogLogHeaderLength);
    return bytes;
  }

  /**
   * Creates a sketch from the result of toUint8Array().
   * @param {Uint8Array} bytes
   * @param {{ secret?: ArrayBuffer|TypedArray }} [options] The secret of the
   *   sketch, if it has one.
   * @returns {HyperLogLog}
   */
  static fromUint8Array(bytes, options) {
    checkHeader(bytes, kHyperLogLogType, kHyperLogLogHeaderLength);
    const precision = bytes[3];
    if (precision < 4 || precision > 18 ||
        bytes.length !== kHyperLogLogHeaderLength + (1 << precision)) {
      throw invalidBytes(bytes, 'is not a valid serialized HyperLogLog');
    }
    const sketch = new HyperLogLog({ precision });
    sketch.#keys = readKeys(bytes, dataView(bytes), 4, options);
    const registers = sketch.#registers;
    const maxRank = 65 - precision;
    TypedArrayPrototypeSet(
      registers,
      TypedArrayPrototypeSubarray(bytes, kHyperLogLogHeaderLength));
    for (let i = 0; i < registers.length; i++) {
      if (registers[i] > maxRank) {
        throw invalidBytes(bytes, 'is not a valid serialized HyperLogLog');
      }
    }
    return sketch;
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectSketch('HyperLogLog', {
      precision: this.#precision,
    }, depth, options, inspect);
  }
}

setToStringTag(HyperLogLog, 'HyperLogLog');

const kMaxDepth = 32;
const kMaxCells = 2 ** 28;

function validateCount(count) {
  if (typeof count !== 'number') {
    throw new ERR_INVALID_ARG_TYPE('count', 'number', count);
  }
  if (!(count >= 0 && count !== Infinity)) {
    throw new ERR_OUT_OF_RANGE('count', '>= 0 and finite', count);
  }
}

/**
 * A Count-Min sketch, which estimates how many times each key has been
 * added (or the sum of the counts added for it) in a fixed amount of
 * memory. An estimate is never less than the true count, and with
 * probability 1 - delta it is at most epsilon * total more.
 */
class CountMinSketch {
  // The counters: `depth` rows of `width` counters, row after row.
  #counters;
  #width = 0;
  #depth = 0;
  #scale = 0;
  #keys;
  #conservative;
  #total = 0;

  /**
   * @param {{
   *   width?: number,
   *   depth?: number,
   *   epsilon?: number,
   *   delta?: number,
   *   update?: 'standard' | 'conservative',
   *   seed?: number,
   *   secret?: ArrayBuffer|TypedArray,
   * }} options
   */
  constructor(options) {
    validateObject(options, 'options');
    const {
      width,
      depth,
      epsilon,
      delta,
      update = 'standard',
    } = options;
    validateOneOf(update, 'options.update', ['standard', 'conservative']);
    const keys = createKeys(options);
    let w;
    let d;
    if (epsilon !== undefined || delta !== undefined) {
      if (width !== undefined || depth !== undefined) {
        throw new ERR_INVALID_ARG_VALUE(
          'options', withoutSecret(options),
          'cannot have both epsilon or delta and width or depth');
      }
      const e = epsilon === undefined ? 0.001 : epsilon;
      const p = delta === undefined ? 0.01 : delta;
      validateNumber(e, 'options.epsilon');
      validateNumber(p, 'options.delta');
      if (!(e > 0 && e < 1)) {
        throw new ERR_OUT_OF_RANGE('options.epsilon', '> 0 and < 1', e);
      }
      if (!(p > 0 && p < 1)) {
        throw new ERR_OUT_OF_RANGE('options.delta', '> 0 and < 1', p);
      }
      // width = e / epsilon and depth = ln(1 / delta), as in Cormode and
      // Muthukrishnan.
      w = MathCeil(MathE / e);
      d = MathCeil(MathLog(1 / p));
      if (d > kMaxDepth) d = kMaxDepth;
    } else {
      if (width === undefined) {
        throw new ERR_INVALID_ARG_VALUE(
          'options', withoutSecret(options), 'must have width or epsilon');
      }
      w = width;
      d = depth === undefined ? 4 : depth;
      validateInteger(w, 'options.width', 1);
      validateInteger(d, 'options.depth', 1, kMaxDepth);
    }
    if (w * d > kMaxCells) {
      throw new ERR_INVALID_ARG_VALUE(
        'options', withoutSecret(options), `needs more than 2 ** 28 counters`);
    }
    this.#width = w;
    this.#depth = d;
    this.#scale = w / kTwo32;
    this.#keys = keys;
    this.#conservative = update === 'conservative';
    this.#counters = new Float64Array(w * d);
  }

  /**
   * The number of counters in each row.
   * @type {number}
   */
  get width() {
    return this.#width;
  }

  /**
   * The number of rows.
   * @type {number}
   */
  get depth() {
    return this.#depth;
  }

  /** @type {'standard' | 'conservative'} */
  get update() {
    return this.#conservative ? 'conservative' : 'standard';
  }

  /**
   * The seed, or undefined for a sketch with a secret.
   * @type {number | undefined}
   */
  get seed() {
    return this.#keys.seed;
  }

  /**
   * The sum of all counts that have been added.
   * @type {number}
   */
  get total() {
    return this.#total;
  }

  /**
   * Adds count to the count of a key.
   * @param {string|number|bigint|ArrayBufferView} key
   * @param {number} [count]
   * @returns {number} The new estimate for the key.
   */
  add(key, count = 1) {
    validateCount(count);
    hashKey(key, this.#keys);
    const h1 = hashes[0];
    const h2 = hashes[1] | 1;
    const counters = this.#counters;
    const width = this.#width;
    const scale = this.#scale;
    const depth = this.#depth;
    this.#total += count;
    let estimate = Infinity;
    if (this.#conservative) {
      // Conservative update: raise each counter only as far as the new
      // estimate, which reduces the overestimate.
      for (let i = 0; i < depth; i++) {
        const c = counters[i * width +
          MathFloor(((h1 + MathImul(i, h2)) >>> 0) * scale)];
        if (c < estimate) estimate = c;
      }
      estimate += count;
      for (let i = 0; i < depth; i++) {
        const index = i * width +
          MathFloor(((h1 + MathImul(i, h2)) >>> 0) * scale);
        if (counters[index] < estimate) counters[index] = estimate;
      }
      return estimate;
    }
    for (let i = 0; i < depth; i++) {
      const index = i * width +
        MathFloor(((h1 + MathImul(i, h2)) >>> 0) * scale);
      const c = (counters[index] += count);
      if (c < estimate) estimate = c;
    }
    return estimate;
  }

  /**
   * @param {string|number|bigint|ArrayBufferView} key
   * @returns {number} The estimated count of the key: never less than its
   *   true count.
   */
  estimate(key) {
    hashKey(key, this.#keys);
    const h1 = hashes[0];
    const h2 = hashes[1] | 1;
    const counters = this.#counters;
    const width = this.#width;
    const scale = this.#scale;
    let estimate = Infinity;
    for (let i = 0, depth = this.#depth; i < depth; i++) {
      const c = counters[i * width +
        MathFloor(((h1 + MathImul(i, h2)) >>> 0) * scale)];
      if (c < estimate) estimate = c;
    }
    return estimate;
  }

  /** Removes all counts. */
  clear() {
    TypedArrayPrototypeFill(this.#counters, 0);
    this.#total = 0;
  }

  /**
   * Adds the counts of another sketch with the same width, depth and seed
   * or secret.
   * @param {CountMinSketch} other
   * @returns {CountMinSketch} The sketch.
   */
  merge(other) {
    if (typeof other !== 'object' || other === null ||
        !(#counters in other)) {
      throw new ERR_INVALID_ARG_TYPE('other', 'CountMinSketch', other);
    }
    if (other.#width !== this.#width || other.#depth !== this.#depth ||
        !sameKeys(other.#keys, this.#keys)) {
      throw new ERR_INVALID_ARG_VALUE(
        'other', other, 'must have the same width, depth and seed or secret');
    }
    const counters = this.#counters;
    const from = other.#counters;
    for (let i = 0; i < counters.length; i++) counters[i] += from[i];
    this.#total += other.#total;
    return this;
  }

  /**
   * Serializes the sketch.
   * @returns {Uint8Array}
   */
  toUint8Array() {
    const counters = this.#counters;
    const bytes = newHeader(kCountMinHeaderLength + counters.length * 8,
                            kCountMinType, this.#conservative ? 1 : 0,
                            this.#keys);
    const view = dataView(bytes);
    DataViewPrototypeSetUint32(view, 4, this.#width, true);
    DataViewPrototypeSetUint32(view, 8, this.#depth, true);
    DataViewPrototypeSetUint32(view, 12, this.#keys.tag, true);
    DataViewPrototypeSetFloat64(view, 16, this.#total, true);
    if (kLittleEndian) {
      TypedArrayPrototypeSet(
        bytes,
        new Uint8Array(TypedArrayPrototypeGetBuffer(counters)),
        kCountMinHeaderLength);
    } else {
      for (let i = 0; i < counters.length; i++) {
        DataViewPrototypeSetFloat64(view, kCountMinHeaderLength + i * 8,
                                    counters[i], true);
      }
    }
    return bytes;
  }

  /**
   * Creates a sketch from the result of toUint8Array().
   * @param {Uint8Array} bytes
   * @param {{ secret?: ArrayBuffer|TypedArray }} [options] The secret of the
   *   sketch, if it has one.
   * @returns {CountMinSketch}
   */
  static fromUint8Array(bytes, options) {
    checkHeader(bytes, kCountMinType, kCountMinHeaderLength);
    const view = dataView(bytes);
    const width = DataViewPrototypeGetUint32(view, 4, true);
    const depth = DataViewPrototypeGetUint32(view, 8, true);
    if (width < 1 || depth < 1 || depth > kMaxDepth ||
        width * depth > kMaxCells || bytes[3] > 1 ||
        bytes.length !== kCountMinHeaderLength + width * depth * 8) {
      throw invalidBytes(bytes, 'is not a valid serialized CountMinSketch');
    }
    const sketch = new CountMinSketch({
      width,
      depth,
      update: bytes[3] === 1 ? 'conservative' : 'standard',
    });
    sketch.#keys = readKeys(bytes, view, 12, options);
    sketch.#total = DataViewPrototypeGetFloat64(view, 16, true);
    const counters = sketch.#counters;
    if (kLittleEndian) {
      TypedArrayPrototypeSet(
        new Uint8Array(TypedArrayPrototypeGetBuffer(counters)),
        TypedArrayPrototypeSubarray(bytes, kCountMinHeaderLength));
    } else {
      for (let i = 0; i < counters.length; i++) {
        counters[i] = DataViewPrototypeGetFloat64(
          view, kCountMinHeaderLength + i * 8, true);
      }
    }
    // A comparison with NaN is false.
    let valid = sketch.#total >= 0;
    for (let i = 0; valid && i < counters.length; i++) valid = counters[i] >= 0;
    if (!valid) {
      throw invalidBytes(bytes, 'is not a valid serialized CountMinSketch');
    }
    return sketch;
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectSketch('CountMinSketch', {
      width: this.#width,
      depth: this.#depth,
      total: this.#total,
    }, depth, options, inspect);
  }
}

setToStringTag(CountMinSketch, 'CountMinSketch');

// With fewer than 2 hashes, there is nothing to estimate from.
const kMinHashes = 2;
const kMaxHashes = 2 ** 24;
// The buffer of hashes starts with room for this many.
const kInitialHashes = 16;
// The positions of the halves of a 64-bit integer in the two 32-bit ones that
// share its memory.
const kLow = kLittleEndian ? 0 : 1;
const kHigh = 1 - kLow;

// The 64-bit integers are read and written as pairs of 32-bit ones, as reading
// them as bigints would allocate.
function wordsOf(hashes64) {
  return new Uint32Array(TypedArrayPrototypeGetBuffer(hashes64));
}

// Compares the hash at index i of a with the one at index j of b.
function compareHashes(a, i, b, j) {
  const high = a[2 * i + kHigh] - b[2 * j + kHigh];
  return high !== 0 ? high : a[2 * i + kLow] - b[2 * j + kLow];
}

/**
 * A sketch of the k smallest hashes of the keys added to it, which estimates
 * the number of distinct keys. Its serialized form is ordered by importance:
 * the start of it is a sketch with a smaller k.
 */
class ProgressiveSketch {
  // The hashes. The first #size are the smallest distinct ones, in ascending
  // order, and those after them, up to #length, have been added since, in any
  // order and possibly more than once. Sorting them only when the buffer is
  // full makes the amortized time of add() O(log k); inserting each one in its
  // place would take O(k).
  #hashes = new BigUint64Array(kInitialHashes);
  #words = wordsOf(this.#hashes);
  #size = 0;
  #length = 0;
  #capacity = 0;
  // Whether no hash has been left out. Hashes are only left out when there are
  // more than #capacity, so when this is false, #size is #capacity.
  #exact = true;
  // The largest hash that is kept, when #size is #capacity.
  #full = false;
  #maxLow = 0;
  #maxHigh = 0;
  #keys;

  /**
   * @param {{
   *   capacity?: number,
   *   seed?: number,
   *   secret?: ArrayBuffer|TypedArray,
   * }} [options]
   */
  constructor(options = kEmptyObject) {
    validateObject(options, 'options');
    const { capacity = 1024 } = options;
    validateInteger(capacity, 'options.capacity', kMinHashes, kMaxHashes);
    this.#keys = createKeys(options);
    this.#capacity = capacity;
  }

  /**
   * The maximum number of hashes to keep.
   * @type {number}
   */
  get capacity() {
    return this.#capacity;
  }

  /**
   * The number of hashes that are kept.
   * @type {number}
   */
  get size() {
    this.#sort();
    return this.#size;
  }

  /**
   * Whether the sketch has the hash of every key, so that count() is exact.
   * @type {boolean}
   */
  get exact() {
    this.#sort();
    return this.#exact;
  }

  /**
   * The seed, or undefined for a sketch with a secret.
   * @type {number | undefined}
   */
  get seed() {
    return this.#keys.seed;
  }

  // Replaces the buffer with one that has room for more hashes.
  #resize(capacity) {
    const hashes64 = new BigUint64Array(capacity);
    TypedArrayPrototypeSet(
      hashes64, TypedArrayPrototypeSubarray(this.#hashes, 0, this.#length));
    this.#hashes = hashes64;
    this.#words = wordsOf(hashes64);
  }

  // Puts the hashes that were added since the last time in order.
  #sort() {
    if (this.#length !== this.#size) this.#keepSmallest();
  }

  // Sorts the first #length hashes, removes the duplicates, and keeps the
  // smallest #capacity.
  #keepSmallest() {
    const length = this.#length;
    const capacity = this.#capacity;
    const words = this.#words;
    TypedArrayPrototypeSort(
      TypedArrayPrototypeSubarray(this.#hashes, 0, length));
    let size = 0;
    for (let i = 0; i < length; i++) {
      if (size !== 0 && compareHashes(words, i, words, size - 1) === 0) continue;
      if (size === capacity) {
        this.#exact = false;
        break;
      }
      words[2 * size] = words[2 * i];
      words[2 * size + 1] = words[2 * i + 1];
      size++;
    }
    this.#size = size;
    this.#length = size;
    this.#full = size === capacity;
    if (this.#full) {
      this.#maxLow = words[2 * size - 2 + kLow];
      this.#maxHigh = words[2 * size - 2 + kHigh];
    }
  }

  /**
   * Adds a key.
   * @param {string|number|bigint|ArrayBufferView} key
   * @returns {ProgressiveSketch} The sketch.
   */
  add(key) {
    hashKey(key, this.#keys);
    const low = hashes[0] >>> 0;
    const high = hashes[1] >>> 0;
    if (this.#full && high >= this.#maxHigh) {
      if (high > this.#maxHigh || low > this.#maxLow) {
        this.#exact = false;
        return this;
      }
      // The largest hash that is kept.
      if (low === this.#maxLow) return this;
    }
    const length = this.#length;
    const words = this.#words;
    words[2 * length + kLow] = low;
    words[2 * length + kHigh] = high;
    this.#length = length + 1;
    if (2 * length + 2 === words.length) this.#makeRoom();
    return this;
  }

  #makeRoom() {
    this.#keepSmallest();
    // At least half of the buffer must be free, so that the time that sorting
    // takes is spread over that many calls.
    const length = this.#hashes.length;
    if (this.#size > length / 2) this.#resize(length * 2);
  }

  /**
   * Estimates the number of distinct keys that have been added.
   * @returns {number} The number of keys, which is exact if exact is true.
   */
  count() {
    this.#sort();
    const size = this.#size;
    if (this.#exact) return size;
    // The hashes are uniformly distributed, so if the largest one that is kept
    // is at a fraction u of their range, the others are about u of all.
    const u = (this.#maxHigh + this.#maxLow / kTwo32) / kTwo32;
    return MathRound((size - 1) / u);
  }

  /** Removes all keys. */
  clear() {
    this.#size = 0;
    this.#length = 0;
    this.#exact = true;
    this.#full = false;
  }

  #checkOther(other) {
    if (typeof other !== 'object' || other === null || !(#hashes in other)) {
      throw new ERR_INVALID_ARG_TYPE('other', 'ProgressiveSketch', other);
    }
    if (!sameKeys(other.#keys, this.#keys)) {
      throw new ERR_INVALID_ARG_VALUE(
        'other', other, 'must have the same seed or secret');
    }
  }

  /**
   * Adds the keys of another sketch with the same seed or secret. If the other
   * sketch is not exact and has a smaller capacity, the capacity of this sketch
   * is reduced to it, because larger hashes can be missing from the other.
   * @param {ProgressiveSketch} other
   * @returns {ProgressiveSketch} The sketch.
   */
  merge(other) {
    this.#checkOther(other);
    if (other === this) return this;
    this.#sort();
    other.#sort();
    const size = this.#size;
    const length = size + other.#size;
    if (!other.#exact) {
      this.#exact = false;
      this.#capacity = MathMin(this.#capacity, other.#capacity);
    }
    // There must also be room for the next hash that is added.
    if (length >= this.#hashes.length) {
      this.#resize(MathMax(length + 1, this.#hashes.length * 2));
    }
    TypedArrayPrototypeSet(
      this.#hashes,
      TypedArrayPrototypeSubarray(other.#hashes, 0, other.#size), size);
    this.#length = length;
    this.#keepSmallest();
    return this;
  }

  /**
   * Estimates the Jaccard similarity of the sets of keys of two sketches: the
   * number of keys in both divided by the number of keys in either.
   * @param {ProgressiveSketch} other A sketch with the same seed or secret.
   * @returns {number} From 0 to 1, or 1 when both are empty.
   */
  similarity(other) {
    this.#checkOther(other);
    this.#sort();
    other.#sort();
    // The smallest hashes of the union are a uniform sample of its keys. As in
    // merge(), it can't be larger than a sketch that is not exact.
    const max = MathMin(this.#exact ? Infinity : this.#size,
                        other.#exact ? Infinity : other.#size);
    const a = this.#words;
    const b = other.#words;
    let i = 0;
    let j = 0;
    let both = 0;
    let either = 0;
    while (either < max && (i < this.#size || j < other.#size)) {
      const order = i === this.#size ? 1 :
        (j === other.#size ? -1 : compareHashes(a, i, b, j));
      if (order <= 0) i++;
      if (order >= 0) j++;
      if (order === 0) both++;
      either++;
    }
    return either === 0 ? 1 : both / either;
  }

  /**
   * Serializes the sketch. The result can be cut short after any number of
   * bytes that leaves at least 2 hashes.
   * @returns {Uint8Array}
   */
  toUint8Array() {
    this.#sort();
    const size = this.#size;
    const bytes = newHeader(kProgressiveHeaderLength + size * 8,
                            kProgressiveType, this.#exact ? 1 : 0, this.#keys);
    const view = dataView(bytes);
    DataViewPrototypeSetUint32(view, 4, this.#keys.tag, true);
    DataViewPrototypeSetUint32(view, 8, size, true);
    DataViewPrototypeSetUint32(view, 12, this.#capacity, true);
    if (kLittleEndian) {
      TypedArrayPrototypeSet(
        bytes,
        new Uint8Array(TypedArrayPrototypeGetBuffer(this.#hashes), 0, size * 8),
        kProgressiveHeaderLength);
    } else {
      const words = this.#words;
      for (let i = 0; i < size; i++) {
        const offset = kProgressiveHeaderLength + i * 8;
        DataViewPrototypeSetUint32(view, offset, words[2 * i + kLow], true);
        DataViewPrototypeSetUint32(view, offset + 4, words[2 * i + kHigh], true);
      }
    }
    return bytes;
  }

  /**
   * Creates a sketch from the result of toUint8Array(), or from the start of
   * it. An incomplete hash at the end is ignored.
   * @param {Uint8Array} bytes
   * @param {{ secret?: ArrayBuffer|TypedArray }} [options] The secret of the
   *   sketch, if it has one.
   * @returns {ProgressiveSketch}
   */
  static fromUint8Array(bytes, options) {
    checkHeader(bytes, kProgressiveType, kProgressiveHeaderLength);
    const view = dataView(bytes);
    const total = DataViewPrototypeGetUint32(view, 8, true);
    const capacity = DataViewPrototypeGetUint32(view, 12, true);
    const exact = bytes[3] === 1;
    const received =
      MathFloor((bytes.length - kProgressiveHeaderLength) / 8);
    if (bytes[3] > 1 || capacity < kMinHashes || capacity > kMaxHashes ||
        total > capacity || (!exact && total !== capacity) ||
        bytes.length > kProgressiveHeaderLength + total * 8) {
      throw invalidBytes(bytes, 'is not a valid serialized ProgressiveSketch');
    }
    const cut = received < total;
    if (cut && received < kMinHashes) {
      throw invalidBytes(bytes, 'has been cut too short');
    }
    const sketch =
      new ProgressiveSketch({ capacity: cut ? received : capacity });
    sketch.#keys = readKeys(bytes, view, 4, options);
    if (received >= kInitialHashes) sketch.#resize(received + 1);
    const words = sketch.#words;
    if (kLittleEndian) {
      TypedArrayPrototypeSet(
        new Uint8Array(TypedArrayPrototypeGetBuffer(words)),
        TypedArrayPrototypeSubarray(bytes, kProgressiveHeaderLength,
                                    kProgressiveHeaderLength + received * 8));
    } else {
      for (let i = 0; i < received; i++) {
        const offset = kProgressiveHeaderLength + i * 8;
        words[2 * i + kLow] = DataViewPrototypeGetUint32(view, offset, true);
        words[2 * i + kHigh] =
          DataViewPrototypeGetUint32(view, offset + 4, true);
      }
    }
    for (let i = 1; i < received; i++) {
      if (compareHashes(words, i - 1, words, i) >= 0) {
        throw invalidBytes(bytes, 'is not a valid serialized ProgressiveSketch');
      }
    }
    sketch.#length = received;
    sketch.#keepSmallest();
    sketch.#exact = exact && !cut;
    return sketch;
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectSketch('ProgressiveSketch', {
      capacity: this.#capacity,
      size: this.size,
      exact: this.#exact,
    }, depth, options, inspect);
  }
}

setToStringTag(ProgressiveSketch, 'ProgressiveSketch');

// TopK -----------------------------------------------------------------------

const kMaxTopKeys = 2 ** 23; // A Map holds a little less than 2 ** 24 keys.

/**
 * Finds the most frequent keys of a stream while storing at most `capacity`
 * keys, with the Space-Saving algorithm of Ahmed Metwally, Divyakant Agrawal
 * and Amr El Abbadi, "Efficient computation of frequent and top-k elements in
 * data streams" (2005).
 *
 * When a new key arrives and all slots are taken, it replaces the key with the
 * lowest count m. The new key can have occurred up to m times before, so it
 * starts from a count of m with an error of m. This keeps these invariants:
 *
 * - The true count of a stored key is from count - error to count.
 * - An error, and the true count of a key that is not stored, is at most the
 *   lowest count when all slots are taken, and 0 before that.
 * - The sum of the counts is at most the total, so the lowest one is at most
 *   total / capacity.
 */
class TopK {
  #capacity = 0;
  #total = 0;
  #slots = new SafeMap(); // key -> slot
  // The key, count and error of each slot. The slots in use are the first
  // #slots.size ones.
  #keys = [];
  #counts;
  #errors;
  // A binary heap of the slots in use, with the lowest count at the root, and
  // the position of each slot in it. A linked list of buckets with the same
  // count, as in the paper, takes constant time to add 1, but is not faster in
  // practice for streams in which some keys are frequent, and would be slow for
  // other counts.
  #heap;
  #positions;

  /**
   * @param {{ capacity: number }} options
   */
  constructor(options) {
    validateObject(options, 'options');
    const { capacity } = options;
    validateInteger(capacity, 'options.capacity', 1, kMaxTopKeys);
    this.#capacity = capacity;
    this.#counts = new Float64Array(capacity);
    this.#errors = new Float64Array(capacity);
    this.#heap = new Uint32Array(capacity);
    this.#positions = new Uint32Array(capacity);
  }

  /**
   * The maximum number of keys that are stored.
   * @type {number}
   */
  get capacity() {
    return this.#capacity;
  }

  /**
   * The number of keys that are stored.
   * @type {number}
   */
  get size() {
    return this.#slots.size;
  }

  /**
   * The sum of all counts that have been added.
   * @type {number}
   */
  get total() {
    return this.#total;
  }

  /**
   * The upper bound of all errors, and of the count of a key that is not
   * stored. It is 0 while all counts are exact.
   * @type {number}
   */
  get maxError() {
    return this.#slots.size < this.#capacity ? 0 : this.#counts[this.#heap[0]];
  }

  // Moves a slot, whose count is `count`, from position i towards the root.
  #siftUp(i, slot, count) {
    const heap = this.#heap;
    const positions = this.#positions;
    const counts = this.#counts;
    while (i > 0) {
      const parent = (i - 1) >> 1;
      const other = heap[parent];
      if (counts[other] <= count) break;
      heap[i] = other;
      positions[other] = i;
      i = parent;
    }
    heap[i] = slot;
    positions[slot] = i;
  }

  // Moves a slot, whose count is `count`, from position i away from the root.
  #siftDown(i, slot, count) {
    const heap = this.#heap;
    const positions = this.#positions;
    const counts = this.#counts;
    const size = this.#slots.size;
    for (;;) {
      let child = 2 * i + 1;
      if (child >= size) break;
      let other = heap[child];
      let lowest = counts[other];
      if (child + 1 < size) {
        const right = heap[child + 1];
        if (counts[right] < lowest) {
          child++;
          other = right;
          lowest = counts[right];
        }
      }
      if (lowest >= count) break;
      heap[i] = other;
      positions[other] = i;
      i = child;
    }
    heap[i] = slot;
    positions[slot] = i;
  }

  /**
   * Adds count to the count of key.
   * @param {any} key
   * @param {number} [count] A finite number that is 0 or greater.
   * @returns {TopK} this
   */
  add(key, count = 1) {
    validateCount(count);
    // Do not replace a key by one that has not occurred.
    if (count === 0) return this;
    this.#total += count;
    const slots = this.#slots;
    const counts = this.#counts;
    let slot = slots.get(key);
    if (slot !== undefined) {
      this.#siftDown(this.#positions[slot], slot, counts[slot] += count);
      return this;
    }
    // As in a Map, a key of -0 is stored as 0.
    if (key === 0) key = 0;
    const size = slots.size;
    if (size < this.#capacity) {
      slots.set(key, size);
      ArrayPrototypePush(this.#keys, key);
      counts[size] = count;
      this.#siftUp(size, size, count);
      return this;
    }
    slot = this.#heap[0];
    const lowest = counts[slot];
    slots.delete(this.#keys[slot]);
    slots.set(key, slot);
    this.#keys[slot] = key;
    this.#errors[slot] = lowest;
    this.#siftDown(0, slot, counts[slot] = lowest + count);
    return this;
  }

  #item(slot) {
    return {
      key: this.#keys[slot],
      count: this.#counts[slot],
      error: this.#errors[slot],
    };
  }

  /**
   * @param {any} key
   * @returns {{ key: any, count: number, error: number } | undefined} The
   *   item of key, or undefined when it is not stored.
   */
  get(key) {
    const slot = this.#slots.get(key);
    return slot === undefined ? undefined : this.#item(slot);
  }

  /**
   * Returns the n keys with the highest counts, highest first. Of keys with the
   * same count, those with a smaller error come first.
   * @param {number} [n] All keys when it is left out.
   * @returns {{ key: any, count: number, error: number }[]}
   */
  top(n) {
    const size = this.#slots.size;
    if (n === undefined) {
      n = size;
    } else {
      validateInteger(n, 'n', 0);
      n = MathMin(n, size);
    }
    const order = sortedSlots(this.#counts, this.#errors, size);
    const items = [];
    for (let i = 0; i < n; i++) {
      ArrayPrototypePush(items, this.#item(order[i]));
    }
    return items;
  }

  /** Removes all keys and resets the total to 0. */
  clear() {
    this.#slots.clear();
    this.#keys = [];
    TypedArrayPrototypeFill(this.#errors, 0);
    this.#total = 0;
  }

  /**
   * Adds the counts of another TopK with the same capacity.
   *
   * A key that is only stored by one of them can have occurred up to maxError
   * times in the other one, so this is added to its count and its error. Then
   * the keys with the highest counts are kept. The invariants hold for the
   * result, as shown by Pankaj K. Agarwal et al., "Mergeable summaries" (2012).
   * @param {TopK} other
   * @returns {TopK} this
   */
  merge(other) {
    if (typeof other !== 'object' || other === null || !(#slots in other)) {
      throw new ERR_INVALID_ARG_TYPE('other', 'TopK', other);
    }
    if (other.#capacity !== this.#capacity) {
      throw new ERR_INVALID_ARG_VALUE(
        'other', other, 'must have the same capacity');
    }
    const ownSize = this.#slots.size;
    const otherSize = other.#slots.size;
    const ownMaxError = this.maxError;
    const otherMaxError = other.maxError;
    const keys = [];
    const counts = new Float64Array(ownSize + otherSize);
    const errors = new Float64Array(ownSize + otherSize);
    for (let i = 0; i < ownSize; i++) {
      const key = this.#keys[i];
      const slot = other.#slots.get(key);
      ArrayPrototypePush(keys, key);
      counts[i] = this.#counts[i] +
        (slot === undefined ? otherMaxError : other.#counts[slot]);
      errors[i] = this.#errors[i] +
        (slot === undefined ? otherMaxError : other.#errors[slot]);
    }
    for (let i = 0; i < otherSize; i++) {
      const key = other.#keys[i];
      if (this.#slots.has(key)) continue;
      counts[keys.length] = other.#counts[i] + ownMaxError;
      errors[keys.length] = other.#errors[i] + ownMaxError;
      ArrayPrototypePush(keys, key);
    }

    const order = sortedSlots(counts, errors, keys.length);
    const size = MathMin(keys.length, this.#capacity);
    const total = this.#total + other.#total;
    this.clear();
    this.#total = total;
    for (let i = 0; i < size; i++) {
      const from = order[i];
      this.#slots.set(keys[from], i);
      ArrayPrototypePush(this.#keys, keys[from]);
      this.#counts[i] = counts[from];
      this.#errors[i] = errors[from];
      // Slots in ascending order of their counts are a heap.
      this.#heap[size - 1 - i] = i;
      this.#positions[i] = size - 1 - i;
    }
    return this;
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectSketch('TopK', {
      capacity: this.#capacity,
      size: this.size,
      total: this.#total,
      maxError: this.maxError,
    }, depth, options, inspect);
  }
}

setToStringTag(TopK, 'TopK');

// The first `size` slots, from the highest count to the lowest, and from the
// smallest error to the largest for the same count.
function sortedSlots(counts, errors, size) {
  const order = new Uint32Array(size);
  for (let i = 0; i < size; i++) order[i] = i;
  return TypedArrayPrototypeSort(
    order, (a, b) => counts[b] - counts[a] || errors[a] - errors[b]);
}

module.exports = {
  CountMinSketch,
  HyperLogLog,
  ProgressiveSketch,
  TopK,
};
