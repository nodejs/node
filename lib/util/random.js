'use strict';

const {
  ArrayBuffer,
  ArrayIsArray,
  ArrayPrototypePush,
  ArrayPrototypeReverse,
  ArrayPrototypeSlice,
  BigInt,
  BigUint64Array,
  Float64Array,
  Int32Array,
  IteratorPrototype,
  MathCeil,
  MathFloor,
  MathImul,
  MathLog2,
  MathMax,
  MathMin,
  MathPI,
  MathRound,
  MathSqrt,
  NumberIsInteger,
  NumberIsNaN,
  NumberIsSafeInteger,
  NumberMAX_SAFE_INTEGER,
  NumberMAX_VALUE,
  NumberMIN_SAFE_INTEGER,
  NumberMIN_VALUE,
  ObjectIs,
  ObjectSetPrototypeOf,
  SafeMap,
  Symbol,
  SymbolIterator,
  TypedArrayPrototypeGetBuffer,
  TypedArrayPrototypeGetLength,
  TypedArrayPrototypeSet,
  TypedArrayPrototypeSlice,
  TypedArrayPrototypeSort,
  TypedArrayPrototypeSubarray,
  Uint32Array,
  Uint8Array,
} = primordials;

const {
  codes: {
    ERR_ILLEGAL_CONSTRUCTOR,
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
    ERR_INVALID_RETURN_VALUE,
    ERR_INVALID_STATE,
    ERR_OPERATION_FAILED,
    ERR_OUT_OF_RANGE,
  },
} = require('internal/errors');
const { emitExperimentalWarning, kEmptyObject } = require('internal/util');
const {
  isAnyArrayBuffer,
  isArrayBufferView,
  isBigInt64Array,
  isBigUint64Array,
  isFloat64Array,
  isTypedArray,
  isUint8Array,
} = require('internal/util/types');
const {
  validateArray,
  validateBoolean,
  validateFunction,
  validateInteger,
  validateNumber,
  validateObject,
} = require('internal/validators');
const { isHistogram, kHandle } = require('internal/histogram');
const binding = internalBinding('random');
const {
  createTable,
  fill,
  fillBytes,
  fillFromSource,
  generateSeed,
  hashSeed,
  init,
  kBlockSize,
  kByteGroupSize,
  kMaxTableSize,
  kMaxZipfTableSize,
  kSourceSize,
  kStateSize,
  kZipfStripCount,
  multinomial,
  normalizeLogs,
  tabulate,
} = binding;

emitExperimentalWarning('util/random');

const kCreate = Symbol('kCreate');
const kRestore = Symbol('kRestore');
const kSave = Symbol('kSave');
const kMaxBuffer = 256;
// Below this, fill() copies out of the buffer. It also keeps on-heap typed
// arrays, which are always tiny, away from the binding.
const kMinDirect = 64;
const kMaxUint64 = 0xffff_ffff_ffff_ffffn;
// Up to this length, copying in a loop is faster than TypedArray#set().
const kMaxLoop = 32;
const kTableDelay = 2;
// Limits the time that is spent on a single value.
const kMaxTerms = 2 ** 16;
const kMaxRejections = 1e7;
// How many events in a row may be too close to each other to change the time.
const kMaxStalled = 100;
const kMaxPopulation = 2 ** 31;
// Permutations up to this size are stored.
const kMaxStoredPermutation = 4096;
const kPermutationRounds = 6;

// Has to be changed when existing seeds or states start to produce different
// values.
const kStateVersion = 1;
// The part of the native state that belongs to the generator.
const kEngineSize = 48;
// These take the place of the kind in saved states.
const kTruncatedState = -1;
const kRandomState = -2;
const kVectorState = -3;
const kMixtureState = -4;
// As the delay of a table, there is no other way to generate values.
const kAlwaysTable = -1;

// Allocating an ArrayBuffer takes much longer than setting up a sampler, so
// the state and the first buffer of samplers come from a pool. As with Buffer,
// a sampler keeps its whole pool alive.
const kPoolSize = 64 * 1024;
let pool;
let poolOffset = kPoolSize;

// The size has to be a multiple of eight.
function allocate(size) {
  if (poolOffset + size > kPoolSize) {
    pool = new ArrayBuffer(kPoolSize);
    poolOffset = 0;
  }
  const offset = poolOffset;
  poolOffset += size;
  return offset;
}

function encode(...numbers) {
  return new Uint8Array(
    TypedArrayPrototypeGetBuffer(new Float64Array(numbers)));
}

function concatState(chunks) {
  let length = 0;
  for (let i = 0; i < chunks.length; i++) length += chunks[i].length;
  const result = new Uint8Array(length);
  let offset = 0;
  for (let i = 0; i < chunks.length; i++) {
    TypedArrayPrototypeSet(result, chunks[i], offset);
    offset += chunks[i].length;
  }
  return result;
}

function invalidState(state, reason) {
  return new ERR_INVALID_ARG_VALUE('state', state, reason);
}

// States may come from anywhere. Restoring has two steps, so that nothing is
// modified if there is a problem.
class StateReader {
  #state;
  #bytes;
  #offset = 0;

  constructor(state) {
    if (!isUint8Array(state)) {
      throw new ERR_INVALID_ARG_TYPE('state', 'Uint8Array', state);
    }
    this.#state = state;
    // Copied, because the offset of the original might not be aligned.
    this.#bytes = new Uint8Array(TypedArrayPrototypeGetLength(state));
    TypedArrayPrototypeSet(this.#bytes, state);
    if (this.numbers(1)[0] !== kStateVersion) {
      this.fail('was created by an incompatible version of Node.js');
    }
  }

  fail(reason) {
    throw invalidState(this.#state, reason);
  }

  bytes(size) {
    const end = this.#offset + size;
    if (end > this.#bytes.length) this.fail('is too short');
    const result = TypedArrayPrototypeSlice(this.#bytes, this.#offset, end);
    this.#offset = end;
    return result;
  }

  numbers(count) {
    return new Float64Array(
      TypedArrayPrototypeGetBuffer(this.bytes(count * 8)));
  }

  // Checks that the state belongs to the same distribution.
  expect(...expected) {
    const actual = this.numbers(expected.length);
    for (let i = 0; i < expected.length; i++) {
      if (!ObjectIs(actual[i], expected[i])) {
        this.fail('belongs to something else');
      }
    }
  }

  end() {
    if (this.#offset !== this.#bytes.length) this.fail('is too long');
  }
}

// Generates values natively. The arguments are not validated.
class Generator {
  // With a custom source, the function that calls it and the values that it
  // provided. The last element is the position of the next value.
  source;
  values;
  state;
  kind;
  a;
  b;
  c;
  table;
  // The number of values to generate before switching to an alias table. This
  // depends on nothing but the parameters, because the switch affects values.
  delay;
  untilTable;

  constructor(source, kind, seed, stream, a, b, c, table, delay) {
    this.source = source;
    const offset = allocate(kStateSize);
    this.state = new Uint8Array(pool, offset, kStateSize);
    this.kind = kind;
    this.a = a;
    this.b = b;
    this.c = c;
    this.table = table;
    this.delay = delay;
    this.untilTable = MathMax(delay, 0);
    init(this.state, kind, seed, stream, a, b, c);
    if (delay === kAlwaysTable) this.table = tabulate(this.state);
  }

  // A source can do anything, including to an array that is being filled. So
  // only buffers that it cannot access may be used with it.
  get direct() {
    return this.source === undefined;
  }

  // The count has to be a multiple of kBlockSize.
  fill(array, offset, count) {
    if (this.untilTable > 0) {
      const initial = MathMin(count, this.untilTable);
      this.#fill(array, offset, initial);
      this.untilTable -= initial;
      if (this.untilTable === 0) this.table = tabulate(this.state);
      offset += initial;
      count -= initial;
      if (count === 0) return;
    }
    this.#fill(array, offset, count);
  }

  #fill(array, offset, count) {
    if (this.source === undefined) {
      fill(this.state, this.table, array, offset, count);
      return;
    }
    const target = offset === 0 ?
      array : TypedArrayPrototypeSubarray(array, offset);
    fillFromSource(
      this.state, this.table, target, count, this.#getValues(), this.source);
  }

  #getValues() {
    if (this.values === undefined) {
      this.values = new Float64Array(kSourceSize + 1);
      this.values[kSourceSize] = kSourceSize;
    }
    return this.values;
  }

  multinomial(trials, row) {
    const values = this.source === undefined ? undefined : this.#getValues();
    multinomial(this.state, this.table, trials, row, values, this.source);
  }

  [kSave]() {
    if (this.source !== undefined) {
      throw new ERR_INVALID_STATE(
        'The state of a custom source is not accessible');
    }
    return [
      encode(this.kind, this.a, this.b, this.c, this.untilTable),
      TypedArrayPrototypeSlice(this.state, 0, kEngineSize),
    ];
  }

  [kRestore](reader) {
    if (this.source !== undefined) {
      throw new ERR_INVALID_STATE(
        'The state of a custom source is not accessible');
    }
    reader.expect(this.kind, this.a, this.b, this.c);
    const untilTable = reader.numbers(1)[0];
    if (!NumberIsInteger(untilTable) || untilTable % kBlockSize !== 0 ||
        untilTable < 0 || untilTable > MathMax(this.delay, 0)) {
      reader.fail('is corrupt');
    }
    const engine = reader.bytes(kEngineSize);
    return () => {
      if (this.delay > 0) {
        if (untilTable > 0 && this.untilTable === 0) {
          this.table = undefined;
          init(this.state, this.kind, 0n, 0, this.a, this.b, this.c);
        } else if (untilTable === 0 && this.untilTable > 0) {
          this.table = tabulate(this.state);
        }
        this.untilTable = untilTable;
      }
      TypedArrayPrototypeSet(this.state, engine);
    };
  }
}

// Takes the values of another sampler that are within a range.
class TruncatedGenerator {
  parent;
  min;
  max;
  direct = false;

  constructor(parent, min, max) {
    this.parent = parent;
    this.min = min;
    this.max = max;
  }

  fill(array, offset, count) {
    const { parent, min, max } = this;
    const end = offset + count;
    let rejections = 0;
    while (offset < end) {
      const value = parent.sample();
      if (value >= min && value <= max) {
        array[offset++] = value;
        rejections = 0;
      } else if (++rejections === kMaxRejections) {
        throw new ERR_OPERATION_FAILED(
          `found no values from ${min} to ${max} in ${kMaxRejections} attempts`);
      }
    }
  }

  [kSave]() {
    const chunks = [encode(kTruncatedState, this.min, this.max)];
    ArrayPrototypePush(chunks, ...this.parent[kSave]());
    return chunks;
  }

  [kRestore](reader) {
    reader.expect(kTruncatedState, this.min, this.max);
    return this.parent[kRestore](reader);
  }
}

// Takes each value from one of several samplers.
class MixtureGenerator {
  parents;
  selector;
  indexes = new Float64Array(kMaxBuffer);
  direct = false;

  constructor(parents, selector) {
    this.parents = parents;
    this.selector = selector;
  }

  // The count is at most kMaxBuffer.
  fill(array, offset, count) {
    const { parents, indexes } = this;
    this.selector.fill(
      count === kMaxBuffer ?
        indexes : TypedArrayPrototypeSubarray(indexes, 0, count));
    for (let i = 0; i < count; i++) {
      array[offset + i] = parents[indexes[i]].sample();
    }
  }

  [kSave]() {
    const chunks = [encode(kMixtureState, this.parents.length)];
    ArrayPrototypePush(chunks, ...this.selector[kSave]());
    for (let i = 0; i < this.parents.length; i++) {
      ArrayPrototypePush(chunks, ...this.parents[i][kSave]());
    }
    return chunks;
  }

  [kRestore](reader) {
    reader.expect(kMixtureState, this.parents.length);
    const commits = [this.selector[kRestore](reader)];
    for (let i = 0; i < this.parents.length; i++) {
      ArrayPrototypePush(commits, this.parents[i][kRestore](reader));
    }
    return () => {
      for (let i = 0; i < commits.length; i++) commits[i]();
    };
  }
}

let isSampler;

const kNoValues = new Float64Array(0);

// sample() reads from a buffer that is refilled natively, so that most calls
// never leave JavaScript. The size of the buffer has no influence on the
// values.
class Sampler {
  #generator;
  #buffer;
  #position = 0;
  #size = 0;

  constructor(token, generator) {
    if (token !== kCreate) throw new ERR_ILLEGAL_CONSTRUCTOR();
    this.#generator = generator;
    const offset = allocate(kBlockSize * 8);
    this.#buffer = new Float64Array(pool, offset, kBlockSize);
  }

  static {
    isSampler = (value) =>
      typeof value === 'object' && value !== null && #generator in value;
  }

  #refill() {
    // Start small, samplers that are used only a few times are common.
    const size = this.#size === 0 ? kBlockSize : kMaxBuffer;
    const buffer = TypedArrayPrototypeGetLength(this.#buffer) === size ?
      this.#buffer : new Float64Array(size);
    // The buffer remains empty if there is an exception. A custom source may use
    // this sampler, which must not affect the buffer that is being filled.
    this.#buffer = kNoValues;
    this.#size = size;
    this.#position = size;
    this.#generator.fill(buffer, 0, size);
    this.#buffer = buffer;
    this.#size = size;
    this.#position = 0;
  }

  sample() {
    if (this.#position === this.#size) this.#refill();
    return this.#buffer[this.#position++];
  }

  fill(array) {
    validateFillable(array);
    let length = TypedArrayPrototypeGetLength(array);
    let offset = this.#drain(array, 0, length);
    const direct = length - offset;
    if (direct >= kMinDirect && this.#generator.direct &&
        isFloat64Array(array)) {
      const count = direct - direct % kBlockSize;
      this.#generator.fill(array, offset, count);
      offset += count;
    }
    while (offset < length) {
      this.#refill();
      // A custom source may have detached or resized the array.
      length = MathMin(length, TypedArrayPrototypeGetLength(array));
      if (offset >= length) break;
      offset = this.#drain(array, offset, length);
    }
    return array;
  }

  #drain(array, offset, length) {
    const count = MathMin(this.#size - this.#position, length - offset);
    if (count > 0) {
      copyValues(this.#buffer, this.#position, count, array, offset);
      this.#position += count;
    }
    return offset + count;
  }

  // Both ends are inclusive.
  truncate(min, max) {
    validateNumber(min, 'min');
    validateNumber(max, 'max');
    if (NumberIsNaN(min)) throw new ERR_OUT_OF_RANGE('min', 'a number', min);
    if (!(max >= min)) throw new ERR_OUT_OF_RANGE('max', `>= ${min}`, max);
    return new Sampler(kCreate, new TruncatedGenerator(this, min, max));
  }

  getState() {
    return concatState([encode(kStateVersion), ...this[kSave]()]);
  }

  setState(state) {
    const reader = new StateReader(state);
    const commit = this[kRestore](reader);
    reader.end();
    commit();
    return this;
  }

  [kSave]() {
    const chunks = this.#generator[kSave]();
    const values = TypedArrayPrototypeSlice(
      this.#buffer, this.#position, this.#size);
    ArrayPrototypePush(
      chunks,
      encode(values.length),
      new Uint8Array(TypedArrayPrototypeGetBuffer(values)));
    return chunks;
  }

  [kRestore](reader) {
    const commit = this.#generator[kRestore](reader);
    const count = reader.numbers(1)[0];
    if (!NumberIsInteger(count) || count < 0 || count > kMaxBuffer) {
      reader.fail('is corrupt');
    }
    const values = reader.numbers(count);
    return () => {
      commit();
      this.#buffer = new Float64Array(kMaxBuffer);
      this.#size = kMaxBuffer;
      this.#position = kMaxBuffer - count;
      TypedArrayPrototypeSet(this.#buffer, values, this.#position);
    };
  }

  *[SymbolIterator]() {
    while (true) yield this.sample();
  }
}

// Generates several values that depend on each other.
class VectorSampler {
  #size;
  #parts;
  #generate;

  // The parts are everything that has a state.
  constructor(token, size, parts, generate) {
    if (token !== kCreate) throw new ERR_ILLEGAL_CONSTRUCTOR();
    this.#size = size;
    this.#parts = parts;
    this.#generate = generate;
  }

  get size() {
    return this.#size;
  }

  sample() {
    const row = new Float64Array(this.#size);
    this.#generate(row);
    return row;
  }

  fill(array) {
    validateFillable(array);
    const length = TypedArrayPrototypeGetLength(array);
    if (length % this.#size !== 0) {
      throw new ERR_INVALID_ARG_VALUE(
        'array', array, `must have a length that is a multiple of ${this.#size}`);
    }
    const row = new Float64Array(this.#size);
    for (let offset = 0; offset < length; offset += this.#size) {
      this.#generate(row);
      // A custom source may have detached or resized the array.
      if (TypedArrayPrototypeGetLength(array) < offset + this.#size) break;
      copyValues(row, 0, this.#size, array, offset);
    }
    return array;
  }

  getState() {
    const chunks = [encode(kStateVersion, kVectorState, this.#size)];
    for (let i = 0; i < this.#parts.length; i++) {
      ArrayPrototypePush(chunks, ...this.#parts[i][kSave]());
    }
    return concatState(chunks);
  }

  setState(state) {
    const reader = new StateReader(state);
    reader.expect(kVectorState, this.#size);
    const commits = [];
    for (let i = 0; i < this.#parts.length; i++) {
      ArrayPrototypePush(commits, this.#parts[i][kRestore](reader));
    }
    reader.end();
    for (let i = 0; i < commits.length; i++) commits[i]();
    return this;
  }

  *[SymbolIterator]() {
    while (true) yield this.sample();
  }
}

// Every number below count once, in an order that looks random. Large ones are
// not stored. A Feistel network maps the pairs of a left number below #left and
// a right number below #right to each other. Results that are too large are
// mapped again, which has to lead back to one that is not.
class Permutation {
  #size;
  #stored;
  #left;
  #right;
  #keys;

  constructor(token, size, uniform) {
    if (token !== kCreate) throw new ERR_ILLEGAL_CONSTRUCTOR();
    this.#size = size;
    if (size <= kMaxStoredPermutation) {
      // The network is not good at tiny sizes.
      const stored = new Uint32Array(size);
      for (let i = 0; i < size; i++) {
        const j = MathFloor(uniform.sample() * (i + 1));
        stored[i] = stored[j];
        stored[j] = i;
      }
      this.#stored = stored;
      return;
    }
    this.#left = MathCeil(MathSqrt(size));
    this.#right = MathCeil(size / this.#left);
    this.#keys = new Int32Array(kPermutationRounds);
    for (let i = 0; i < kPermutationRounds; i++) {
      this.#keys[i] = MathFloor(uniform.sample() * 2 ** 32);
    }
  }

  get size() {
    return this.#size;
  }

  get(index) {
    validateInteger(index, 'index', 0, this.#size - 1);
    return this.#map(index);
  }

  #map(index) {
    if (this.#stored !== undefined) return this.#stored[index];
    const leftSize = this.#left;
    const rightSize = this.#right;
    const keys = this.#keys;
    do {
      // Both are always below 2 ** 26, integer operations are faster.
      let right = (index / leftSize) | 0;
      let left = (index - right * leftSize) | 0;
      for (let i = 0; i < kPermutationRounds; i += 2) {
        left = (left + ((mix(right, keys[i]) * leftSize) | 0)) | 0;
        if (left >= leftSize) left = (left - leftSize) | 0;
        right = (right + ((mix(left, keys[i + 1]) * rightSize) | 0)) | 0;
        if (right >= rightSize) right = (right - rightSize) | 0;
      }
      index = right * leftSize + left;
    } while (index >= this.#size);
    return index;
  }

  *[SymbolIterator]() {
    for (let i = 0; i < this.#size; i++) yield this.#map(i);
  }
}

// A number from 0 to 1, excluding 1, that depends on both arguments.
function mix(value, key) {
  let x = value ^ key;
  x = MathImul(x ^ (x >>> 16), 0x85ebca6b);
  x = MathImul(x ^ (x >>> 13), 0xc2b2ae35);
  return ((x ^ (x >>> 16)) >>> 0) * 2 ** -32;
}

// Without this, iterators might never reach the end.
function checkStalled(count) {
  if (count >= kMaxStalled) {
    throw new ERR_OPERATION_FAILED(
      'the rate is too high for the precision of the times');
  }
}

// Iterators over the times of events. Generator functions would be simpler, but
// take several times as long. The time since the start is accumulated separately.
// Otherwise, every gap would be rounded to the precision of the start.
class ArrivalIterator {
  #gaps;
  #start;
  #elapsed = 0;
  #time;
  #end;
  #stalled = 0;

  constructor(gaps, start, end) {
    this.#gaps = gaps;
    this.#start = start;
    this.#time = start;
    this.#end = end;
  }

  next() {
    const last = this.#time;
    this.#elapsed += this.#gaps.sample();
    const time = this.#start + this.#elapsed;
    this.#time = time;
    if (!(time < this.#end)) return { value: undefined, done: true };
    if (time === last) {
      checkStalled(++this.#stalled);
    } else {
      this.#stalled = 0;
    }
    return { value: time, done: false };
  }
}

// Candidates arrive at the maximum rate. Each is accepted with the probability
// that corresponds to the rate at that time.
class VariableArrivalIterator {
  #gaps;
  #uniform;
  #rate;
  #maxRate;
  #start;
  #elapsed = 0;
  #time;
  #end;
  #stalled = 0;

  constructor(gaps, uniform, rate, maxRate, start, end) {
    this.#gaps = gaps;
    this.#uniform = uniform;
    this.#rate = rate;
    this.#maxRate = maxRate;
    this.#start = start;
    this.#time = start;
    this.#end = end;
  }

  next() {
    const rate = this.#rate;
    const maxRate = this.#maxRate;
    const end = this.#end;
    let rejections = 0;
    while (true) {
      const last = this.#time;
      this.#elapsed += this.#gaps.sample();
      const time = this.#start + this.#elapsed;
      this.#time = time;
      if (!(time < end)) return { value: undefined, done: true };
      if (time === last) {
        checkStalled(++this.#stalled);
      } else {
        this.#stalled = 0;
      }
      const current = rate(time);
      if (typeof current !== 'number') {
        throw new ERR_INVALID_RETURN_VALUE('a number', 'rate', current);
      }
      if (!(current >= 0 && current <= maxRate)) {
        throw new ERR_OUT_OF_RANGE(
          'the return value of rate', `>= 0 && <= ${maxRate}`, current);
      }
      if (this.#uniform.sample() * maxRate < current) {
        return { value: time, done: false };
      }
      // Without an end, this might go on forever.
      if (++rejections >= kMaxRejections && end === Infinity) {
        throw new ERR_OPERATION_FAILED(
          `found no arrival in ${kMaxRejections} attempts`);
      }
    }
  }
}

// Every interval has a rate of its own. What is left of the time to the next
// event is carried over, measured in events instead of time.
class BurstyArrivalIterator {
  #gaps;
  #rates;
  #interval;
  #start;
  #end;
  // The number of the current interval, and the position in it.
  #index = -1;
  #offset;
  #rate = 0;
  #gap;

  constructor(gaps, rates, interval, start, end) {
    this.#gaps = gaps;
    this.#rates = rates;
    this.#interval = interval;
    this.#start = start;
    this.#end = end;
    this.#offset = interval;
    this.#gap = gaps.sample();
  }

  next() {
    const interval = this.#interval;
    let empty = 0;
    while (true) {
      const left = (interval - this.#offset) * this.#rate;
      if (this.#gap <= left) {
        this.#offset += this.#gap / this.#rate;
        this.#gap = this.#gaps.sample();
        // Rounding must not move it behind the first event of the next interval.
        const time = MathMin(
          this.#start + this.#index * interval + this.#offset,
          this.#start + (this.#index + 1) * interval);
        return time < this.#end ?
          { value: time, done: false } : { value: undefined, done: true };
      }
      if (!(this.#start + (this.#index + 1) * interval < this.#end)) {
        return { value: undefined, done: true };
      }
      // Without an end, this might go on forever.
      if (empty++ === kMaxRejections && this.#end === Infinity) {
        throw new ERR_OPERATION_FAILED(
          `found no arrival in ${kMaxRejections} intervals`);
      }
      const rate = this.#rates.sample();
      if (!(rate >= 0 && rate <= NumberMAX_VALUE)) {
        throw new ERR_OUT_OF_RANGE(
          'the value of rate', 'a finite number that is not negative', rate);
      }
      this.#gap -= left;
      this.#index++;
      this.#offset = 0;
      this.#rate = rate;
    }
  }
}

for (const { prototype } of [ArrivalIterator, VariableArrivalIterator,
                             BurstyArrivalIterator]) {
  ObjectSetPrototypeOf(prototype, IteratorPrototype);
}

function validateFillable(array) {
  if (!isTypedArray(array) || isBigInt64Array(array) ||
      isBigUint64Array(array)) {
    throw new ERR_INVALID_ARG_TYPE(
      'array', 'TypedArray that does not contain BigInts', array);
  }
}

// The range has to be valid.
function copyValues(values, position, count, array, offset) {
  try {
    if (count <= kMaxLoop) {
      for (let i = 0; i < count; i++) {
        array[offset + i] = values[position + i];
      }
    } else {
      TypedArrayPrototypeSet(
        array,
        TypedArrayPrototypeSubarray(values, position, position + count),
        offset);
    }
  } catch {
    // Detached arrays have a length of zero, which leaves immutable array
    // buffers. The binding throws the same error.
    throw new ERR_INVALID_ARG_VALUE(
      'array', array, 'must not be backed by an immutable ArrayBuffer');
  }
}

// Returns the length.
function validateList(list, name) {
  if (ArrayIsArray(list)) return list.length;
  if (isTypedArray(list)) return TypedArrayPrototypeGetLength(list);
  throw new ERR_INVALID_ARG_TYPE(name, ['Array', 'TypedArray'], list);
}

// Copies numbers to a new Float64Array.
function copyNumbers(list, name, min = -NumberMAX_VALUE) {
  const n = validateList(list, name);
  if (n === 0) {
    throw new ERR_INVALID_ARG_VALUE(name, list, 'must not be empty');
  }
  const copy = new Float64Array(n);
  for (let i = 0; i < n; i++) {
    const value = list[i];
    // Creating the name for the error message takes a while.
    if (!(typeof value === 'number' && value >= min &&
          value <= NumberMAX_VALUE)) {
      validateNumber(value, `${name}[${i}]`, min, NumberMAX_VALUE);
    }
    copy[i] = value;
  }
  return copy;
}

function validateSum(values, name) {
  let sum = 0;
  for (let i = 0; i < values.length; i++) sum += values[i];
  if (!(sum > 0 && sum <= NumberMAX_VALUE)) {
    throw new ERR_OUT_OF_RANGE(
      `the sum of ${name}`, 'a positive finite number', sum);
  }
}

function copyWeights(weights, name = 'weights') {
  const copy = copyNumbers(weights, name, 0);
  validateSum(copy, name);
  return copy;
}

// The lower triangular matrix L with L * transpose(L) = matrix, by rows.
function decompose(covariance, n) {
  const invalid = (reason) =>
    new ERR_INVALID_ARG_VALUE('covariance', covariance, reason);
  validateArray(covariance, 'covariance');
  if (covariance.length !== n) throw invalid(`must have ${n} rows`);
  const matrix = new Float64Array(n * n);
  for (let i = 0; i < n; i++) {
    const row = copyNumbers(covariance[i], `covariance[${i}]`);
    if (row.length !== n) throw invalid(`must have ${n} columns`);
    TypedArrayPrototypeSet(matrix, row, i * n);
  }
  const result = new Float64Array(n * n);
  for (let i = 0; i < n; i++) {
    for (let j = 0; j <= i; j++) {
      if (matrix[i * n + j] !== matrix[j * n + i]) {
        throw invalid('must be symmetric');
      }
      let sum = matrix[i * n + j];
      for (let k = 0; k < j; k++) sum -= result[i * n + k] * result[j * n + k];
      // Semidefinite matrices are fine, but are subject to rounding errors.
      const tolerance = 1e-12 *
        MathSqrt(matrix[i * n + i]) * MathSqrt(matrix[j * n + j]);
      if (i === j) {
        if (!(sum >= -tolerance)) throw invalid('must be positive semidefinite');
        result[i * n + i] = sum > tolerance ? MathSqrt(sum) : 0;
      } else if (result[j * n + j] > 0) {
        result[i * n + j] = sum / result[j * n + j];
      } else if (!(sum <= tolerance && sum >= -tolerance)) {
        throw invalid('must be positive semidefinite');
      }
    }
  }
  return result;
}

// Heaps of keys and what belongs to them, in separate arrays. The largest key
// comes first. The index decides between equal keys.
function siftUp(keys, indexes, position, key, index) {
  while (position > 0) {
    const parent = (position - 1) >>> 1;
    if (keys[parent] > key ||
        (keys[parent] === key && indexes[parent] > index)) break;
    keys[position] = keys[parent];
    indexes[position] = indexes[parent];
    position = parent;
  }
  keys[position] = key;
  indexes[position] = index;
}

// Replaces the first item.
function siftDown(keys, indexes, size, key, index) {
  let position = 0;
  while (true) {
    let child = 2 * position + 1;
    if (child >= size) break;
    const right = child + 1;
    if (right < size && (keys[right] > keys[child] ||
        (keys[right] === keys[child] && indexes[right] > indexes[child]))) {
      child = right;
    }
    if (key > keys[child] ||
        (key === keys[child] && index > indexes[child])) break;
    keys[position] = keys[child];
    indexes[position] = indexes[child];
    position = child;
  }
  keys[position] = key;
  indexes[position] = index;
}

function validatePositive(value, name) {
  validateNumber(value, name, NumberMIN_VALUE, NumberMAX_VALUE);
}

function validateArrivalRate(rate) {
  if (typeof rate !== 'number') {
    throw new ERR_INVALID_ARG_TYPE(
      'rate', ['number', 'Function', 'Sampler'], rate);
  }
  validatePositive(rate, 'rate');
}

function validateFinite(value, name) {
  validateNumber(value, name, -NumberMAX_VALUE, NumberMAX_VALUE);
}

function validateProbability(value, name) {
  validateNumber(value, name, 0, 1);
}

function validateNonZeroProbability(value, name) {
  validateNumber(value, name, NumberMIN_VALUE, 1);
}

// Building an alias table pays off after generating a number of values that is
// proportional to its size. Zero means never.
function getTableDelay(size) {
  if (!(size <= kMaxTableSize)) return 0;
  return MathCeil(size * kTableDelay / kBlockSize) * kBlockSize;
}

// Large Zipf distributions have a table of strips, which are ranges of ranks.
function getZipfTableDelay(count) {
  let size = 0;
  for (; count >= 2 * kZipfStripCount; count /= 2) size += kZipfStripCount;
  return getTableDelay(size + MathFloor(count));
}

// Roughly the number of values that are not negligible. This must not use
// functions that are allowed to be inexact, such as Math.log().
function estimateTableSize(variance) {
  return 20 * MathSqrt(variance) + 32;
}

function normalizeSeed(seed) {
  switch (typeof seed) {
    case 'string':
      return hashSeed(seed);
    case 'number':
      validateInteger(seed, 'seed', 0);
      return BigInt(seed);
    case 'bigint':
      if (seed < 0n || seed > kMaxUint64) {
        throw new ERR_OUT_OF_RANGE('seed', '>= 0n && < 2n ** 64n', seed);
      }
      return seed;
    default:
      throw new ERR_INVALID_ARG_TYPE(
        'seed', ['number', 'bigint', 'string', 'Object'], seed);
  }
}

function createRefill(source) {
  let spare;
  return (values) => {
    // The source may use the same sampler, and thereby the same arrays.
    const next = spare ?? new Float64Array(kSourceSize);
    spare = undefined;
    for (let i = 0; i < kSourceSize; i++) {
      const value = source();
      if (typeof value !== 'number') {
        throw new ERR_INVALID_RETURN_VALUE('a number', 'source', value);
      }
      if (!(value >= 0 && value < 1)) {
        throw new ERR_OUT_OF_RANGE(
          'the return value of source', '>= 0 && < 1', value);
      }
      next[i] = value;
    }
    TypedArrayPrototypeSet(values, next);
    spare = next;
  };
}

class SeededRandom {
  #seed;
  #source;
  // The first two are reserved for the methods that return values.
  #streams = 2;
  #uniform;
  #exponential;

  // The argument is either a seed or { source }, a function that returns
  // numbers in [0, 1) just like Math.random().
  constructor(seed = generateSeed()) {
    if (typeof seed === 'object' && seed !== null) {
      const { source } = seed;
      validateFunction(source, 'options.source');
      this.#source = createRefill(source);
    } else {
      this.#seed = normalizeSeed(seed);
    }
    this.#uniform = this.#createWithStream(0, binding.kUniform, 0, 1);
  }

  // Undefined with a custom source.
  get seed() {
    return this.#seed;
  }

  #createGenerator(kind, a = 0, b = 0, c = 0, table = undefined, delay = 0) {
    return new Generator(this.#source, kind, this.#seed ?? 0n,
                         this.#streams++, a, b, c, table, delay);
  }

  #create(kind, a, b, c, table, delay) {
    return new Sampler(
      kCreate, this.#createGenerator(kind, a, b, c, table, delay));
  }

  #createWithStream(stream, kind, a, b) {
    return new Sampler(kCreate, new Generator(
      this.#source, kind, this.#seed ?? 0n, stream, a, b, 0, undefined, 0));
  }

  // The result depends on nothing but the seed and the name.
  fork(name) {
    if (typeof name === 'number') {
      validateInteger(name, 'name');
      name = `${name}`;
    } else if (typeof name !== 'string') {
      throw new ERR_INVALID_ARG_TYPE('name', ['string', 'number'], name);
    }
    if (this.#source !== undefined) {
      throw new ERR_INVALID_STATE('Custom sources cannot be forked');
    }
    return new SeededRandom(hashSeed(name, this.#seed));
  }

  // Does not include samplers that were created before, they have a state of
  // their own.
  getState() {
    const uniform = this.#uniform[kSave]();
    const seed = new BigUint64Array(1);
    seed[0] = this.#seed;
    const chunks = [
      encode(kStateVersion, kRandomState),
      new Uint8Array(TypedArrayPrototypeGetBuffer(seed)),
      encode(this.#streams, this.#exponential === undefined ? 0 : 1),
    ];
    ArrayPrototypePush(chunks, ...uniform);
    if (this.#exponential !== undefined) {
      ArrayPrototypePush(chunks, ...this.#exponential[kSave]());
    }
    return concatState(chunks);
  }

  setState(state) {
    const reader = new StateReader(state);
    reader.expect(kRandomState);
    const seed = new BigUint64Array(
      TypedArrayPrototypeGetBuffer(reader.bytes(8)))[0];
    const { 0: streams, 1: hasExponential } = reader.numbers(2);
    if (!NumberIsSafeInteger(streams) || streams < 2) {
      reader.fail('is corrupt');
    }
    const commitUniform = this.#uniform[kRestore](reader);
    let exponential;
    if (hasExponential !== 0) {
      exponential = this.#createWithStream(1, binding.kExponential, 1, 0);
      exponential[kRestore](reader)();
    }
    reader.end();
    commitUniform();
    this.#seed = seed;
    this.#streams = streams;
    this.#exponential = exponential;
    return this;
  }

  random() {
    return this.#uniform.sample();
  }

  // Returns undefined if the list is empty.
  pick(list) {
    const length = validateList(list, 'list');
    return list[MathFloor(this.#uniform.sample() * length)];
  }

  // Returns distinct elements of the list in random order.
  choose(list, count, options = kEmptyObject) {
    const length = validateList(list, 'list');
    validateInteger(count, 'count', 0, length);
    validateObject(options, 'options');
    const { weights } = options;
    if (weights !== undefined) {
      return this.#chooseWeighted(list, length, count, weights);
    }
    const result = [];
    if (count > length / 8) {
      const copy = ArrayIsArray(list) ?
        ArrayPrototypeSlice(list) : TypedArrayPrototypeSlice(list);
      for (let i = 0; i < count; i++) {
        const j = i + MathFloor(this.#uniform.sample() * (length - i));
        ArrayPrototypePush(result, copy[j]);
        copy[j] = copy[i];
      }
      return result;
    }
    // The same, but the copy exists only where it differs from the list.
    const moved = new SafeMap();
    for (let i = 0; i < count; i++) {
      const j = i + MathFloor(this.#uniform.sample() * (length - i));
      ArrayPrototypePush(result, list[moved.get(j) ?? j]);
      moved.set(j, moved.get(i) ?? i);
    }
    return result;
  }

  // Efraimidis and Spirakis, "Weighted random sampling with a reservoir".
  // Equivalent to choosing one after the other from what is left.
  #chooseWeighted(list, length, count, weights) {
    const copy = copyWeights(weights, 'options.weights');
    if (copy.length !== length) {
      throw new ERR_INVALID_ARG_VALUE(
        'options.weights', weights, `must have a length of ${length}`);
    }
    this.#exponential ??=
      this.#createWithStream(1, binding.kExponential, 1, 0);
    let positive = 0;
    let max = 0;
    for (let i = 0; i < length; i++) {
      if (copy[i] > 0) positive++;
      max = MathMax(max, copy[i]);
    }
    if (positive < count) {
      throw new ERR_OUT_OF_RANGE(
        'count', `<= ${positive}, the number of positive weights`, count);
    }
    const values = this.#exponential.fill(new Float64Array(positive));
    if (count === 0) return [];
    // Dividing by tiny weights could overflow. Powers of two do not change the
    // order of the keys.
    let scale = 1;
    while (max * scale < 2 ** 836 && scale < 2 ** 960) scale *= 2 ** 64;
    // A heap with the smallest keys so far, the largest of them first.
    const keys = new Float64Array(count);
    const indexes = new Float64Array(count);
    let size = 0;
    for (let i = 0, j = 0; i < length; i++) {
      if (copy[i] === 0) continue;
      const value = values[j++];
      const weight = copy[i] * scale;
      let key = value / weight;
      // The weights can be too far apart for any scale. Logarithms keep the
      // order of keys that would overflow, and are larger than all other keys.
      if (key >= 2 ** 1000) {
        key = 2 ** 1000 * (MathLog2(value) - MathLog2(weight));
      }
      if (size < count) {
        siftUp(keys, indexes, size++, key, i);
      } else if (key < keys[0]) {
        siftDown(keys, indexes, size, key, i);
      }
    }
    const result = [];
    while (size > 0) {
      const index = indexes[0];
      size--;
      siftDown(keys, indexes, size, keys[size], indexes[size]);
      ArrayPrototypePush(result, list[index]);
    }
    return ArrayPrototypeReverse(result);
  }

  shuffle(list) {
    const length = validateList(list, 'list');
    for (let i = length - 1; i > 0; i--) {
      const j = MathFloor(this.#uniform.sample() * (i + 1));
      const value = list[i];
      list[i] = list[j];
      list[j] = value;
    }
    return list;
  }

  // Overwrites the whole buffer. Every call has a seed of its own.
  bytes(buffer, options = kEmptyObject) {
    let view = buffer;
    if (isAnyArrayBuffer(buffer)) {
      view = new Uint8Array(buffer);
    } else if (!isArrayBufferView(buffer)) {
      throw new ERR_INVALID_ARG_TYPE(
        'buffer',
        ['ArrayBuffer', 'SharedArrayBuffer', 'Buffer', 'TypedArray', 'DataView'],
        buffer);
    }
    validateObject(options, 'options');
    const { compressibility = 0 } = options;
    validateNumber(compressibility, 'options.compressibility', 0, 1);
    const high = MathFloor(this.#uniform.sample() * 2 ** 32);
    const low = MathFloor(this.#uniform.sample() * 2 ** 32);
    fillBytes(view, high, low, MathRound(compressibility * kByteGroupSize));
    return buffer;
  }

  permutation(count) {
    validateInteger(count, 'count', 1, 2 ** 50);
    return new Permutation(kCreate, count, this.#uniform);
  }

  // The times of independent events. The rate is a number, a function of the
  // time, or a sampler that provides one rate per interval.
  arrivals(rate, options = kEmptyObject) {
    validateObject(options, 'options');
    const { start = 0, end = Infinity, interval } = options;
    let { maxRate } = options;
    const isBursty = isSampler(rate);
    if (isBursty) {
      validatePositive(interval, 'options.interval');
    } else if (interval !== undefined) {
      throw new ERR_INVALID_ARG_VALUE(
        'options.interval', interval, 'must only be used if rate is a Sampler');
    }
    if (typeof rate === 'function') {
      validatePositive(maxRate, 'options.maxRate');
    } else {
      if (!isBursty) validateArrivalRate(rate);
      if (maxRate !== undefined) {
        throw new ERR_INVALID_ARG_VALUE(
          'options.maxRate', maxRate, 'must only be used if rate is a function');
      }
      maxRate = rate;
    }
    validateFinite(start, 'options.start');
    validateNumber(end, 'options.end');
    if (!(end >= start)) {
      throw new ERR_OUT_OF_RANGE('options.end', `>= ${start}`, end);
    }
    if (isBursty) {
      return new BurstyArrivalIterator(
        this.exponential(1), rate, interval, start, end);
    }
    const gaps = this.exponential(maxRate);
    if (typeof rate === 'number') return new ArrivalIterator(gaps, start, end);
    return new VariableArrivalIterator(
      gaps, this.#create(binding.kUniform, 0, 1), rate, maxRate, start, end);
  }

  // Each value comes from one of the samplers.
  mixture(samplers, weights) {
    validateArray(samplers, 'samplers', 1);
    const parents = ArrayPrototypeSlice(samplers);
    for (let i = 0; i < parents.length; i++) {
      if (!isSampler(parents[i])) {
        throw new ERR_INVALID_ARG_TYPE(
          `samplers[${i}]`, 'Sampler', parents[i]);
      }
    }
    if (weights === undefined) {
      weights = new Float64Array(parents.length);
      for (let i = 0; i < parents.length; i++) weights[i] = 1;
    } else if (validateList(weights, 'weights') !== parents.length) {
      throw new ERR_INVALID_ARG_VALUE(
        'weights', weights, `must have a length of ${parents.length}`);
    }
    return new Sampler(
      kCreate, new MixtureGenerator(parents, this.weighted(weights)));
  }

  uniform(min = 0, max = 1) {
    validateFinite(min, 'min');
    validateFinite(max, 'max');
    const width = max - min;
    if (!(width > 0 && width <= NumberMAX_VALUE)) {
      throw new ERR_OUT_OF_RANGE('max', `> ${min}`, max);
    }
    return this.#create(binding.kUniform, min, max);
  }

  // Both ends are inclusive.
  int(min, max) {
    validateInteger(min, 'min', NumberMIN_SAFE_INTEGER, NumberMAX_SAFE_INTEGER);
    validateInteger(max, 'max', min, NumberMAX_SAFE_INTEGER);
    if (!NumberIsSafeInteger(max - min)) {
      throw new ERR_OUT_OF_RANGE(
        'max - min', `<= ${NumberMAX_SAFE_INTEGER}`, max - min);
    }
    return this.#create(binding.kInt, min, max);
  }

  normal(mean = 0, deviation = 1) {
    validateFinite(mean, 'mean');
    validateNumber(deviation, 'deviation', 0, NumberMAX_VALUE);
    return this.#create(binding.kNormal, mean, deviation);
  }

  logNormal(mu = 0, sigma = 1) {
    validateFinite(mu, 'mu');
    validateNumber(sigma, 'sigma', 0, NumberMAX_VALUE);
    return this.#create(binding.kLogNormal, mu, sigma);
  }

  exponential(rate = 1) {
    validatePositive(rate, 'rate');
    return this.#create(binding.kExponential, rate);
  }

  pareto(scale, shape) {
    validatePositive(scale, 'scale');
    validatePositive(shape, 'shape');
    return this.#create(binding.kPareto, scale, shape);
  }

  weibull(scale, shape) {
    validatePositive(scale, 'scale');
    validatePositive(shape, 'shape');
    return this.#create(binding.kWeibull, scale, shape);
  }

  cauchy(location = 0, scale = 1) {
    validateFinite(location, 'location');
    validatePositive(scale, 'scale');
    return this.#create(binding.kCauchy, location, scale);
  }

  logistic(location = 0, scale = 1) {
    validateFinite(location, 'location');
    validatePositive(scale, 'scale');
    return this.#create(binding.kLogistic, location, scale);
  }

  laplace(location = 0, scale = 1) {
    validateFinite(location, 'location');
    validatePositive(scale, 'scale');
    return this.#create(binding.kLaplace, location, scale);
  }

  gumbel(location = 0, scale = 1) {
    validateFinite(location, 'location');
    validatePositive(scale, 'scale');
    return this.#create(binding.kGumbel, location, scale);
  }

  rayleigh(sigma = 1) {
    validatePositive(sigma, 'sigma');
    return this.#create(binding.kRayleigh, sigma);
  }

  triangular(min, max, mode = min + (max - min) / 2) {
    validateFinite(min, 'min');
    validateFinite(max, 'max');
    if (!(max > min && max - min <= NumberMAX_VALUE)) {
      throw new ERR_OUT_OF_RANGE('max', `> ${min}`, max);
    }
    validateNumber(mode, 'mode', min, max);
    return this.#create(binding.kTriangular, min, max, mode);
  }

  // The sum of count uniform values. A fractional part of count is the weight of
  // one more value.
  irwinHall(count) {
    validateNumber(count, 'count', 0, kMaxTerms);
    return this.#create(binding.kIrwinHall, count, 1);
  }

  // The mean of count uniform values. Approaches a uniform distribution when
  // count approaches zero.
  bates(count) {
    validateNumber(count, 'count', 0, kMaxTerms);
    if (count === 0) return this.#create(binding.kUniform, 0, 1);
    return this.#create(binding.kIrwinHall, count, count);
  }

  bernoulli(p = 0.5) {
    validateProbability(p, 'p');
    return this.#create(binding.kBernoulli, p);
  }

  // The number of failures before the first success.
  geometric(p) {
    validateNonZeroProbability(p, 'p');
    return this.#create(binding.kGeometric, p);
  }

  gamma(shape, scale = 1) {
    validatePositive(shape, 'shape');
    validatePositive(scale, 'scale');
    return this.#create(binding.kGamma, shape, scale);
  }

  chiSquared(freedom) {
    validatePositive(freedom, 'freedom');
    return this.#create(binding.kChiSquared, freedom);
  }

  beta(alpha, beta) {
    validatePositive(alpha, 'alpha');
    validatePositive(beta, 'beta');
    return this.#create(binding.kBeta, alpha, beta);
  }

  studentT(freedom) {
    validatePositive(freedom, 'freedom');
    return this.#create(binding.kStudentT, freedom);
  }

  fisherF(freedom1, freedom2) {
    validatePositive(freedom1, 'freedom1');
    validatePositive(freedom2, 'freedom2');
    return this.#create(binding.kFisherF, freedom1, freedom2);
  }

  poisson(mean) {
    validateNumber(mean, 'mean', 0, 2 ** 50);
    return this.#create(
      binding.kPoisson, mean, 0, 0, undefined,
      getTableDelay(estimateTableSize(mean)));
  }

  binomial(trials, p = 0.5) {
    validateInteger(trials, 'trials', 0, 2 ** 50);
    validateProbability(p, 'p');
    const size = MathMin(trials + 1, estimateTableSize(trials * p * (1 - p)));
    return this.#create(
      binding.kBinomial, trials, p, 0, undefined, getTableDelay(size));
  }

  // The number of failures before the given number of successes.
  negativeBinomial(successes, p) {
    validatePositive(successes, 'successes');
    validateNonZeroProbability(p, 'p');
    const size = estimateTableSize(successes * (1 - p) / p / p);
    return this.#create(
      binding.kNegativeBinomial, successes, p, 0, undefined,
      getTableDelay(size));
  }

  // Ranks from 1 to count, rank k has a weight of 1 / k ** exponent.
  zipf(count, exponent = 1) {
    validateInteger(count, 'count', 1, 2 ** 50);
    validateNumber(exponent, 'exponent', 0, 100);
    let delay = 0;
    if (count <= kMaxZipfTableSize) {
      delay = getTableDelay(count);
    } else if (this.#source === undefined) {
      // Not for custom sources. Those may return the same value again and again,
      // which would be rejected forever.
      delay = getZipfTableDelay(count);
    }
    return this.#create(binding.kZipf, count, exponent, 0, undefined, delay);
  }

  // The number of successes in draws without replacement.
  hypergeometric(population, successes, draws) {
    validateInteger(population, 'population', 0, kMaxPopulation);
    validateInteger(successes, 'successes', 0, population);
    validateInteger(draws, 'draws', 0, population);
    return this.#create(binding.kHypergeometric, population, successes, draws,
                        undefined, kAlwaysTable);
  }

  // Angles from -pi to pi.
  vonMises(mean = 0, concentration = 1) {
    validateFinite(mean, 'mean');
    validateNumber(concentration, 'concentration', 0, NumberMAX_VALUE);
    // Exact, unlike the calculation in the kernel would be for large numbers.
    return this.#create(binding.kVonMises, mean % (2 * MathPI), concentration);
  }

  // Indexes into weights.
  weighted(weights) {
    const copy = copyWeights(weights);
    return this.#create(
      binding.kTable, 0, copy.length, 0, createTable(copy));
  }

  // Values that are distributed like existing data.
  empirical(data, options = kEmptyObject) {
    validateObject(options, 'options');
    const { interpolate = false, weights } = options;
    validateBoolean(interpolate, 'options.interpolate');
    if (isHistogram(data)) {
      if (interpolate || weights !== undefined) {
        throw new ERR_INVALID_ARG_VALUE(
          'options', options, 'must be empty if data is a Histogram');
      }
      const buckets = data[kHandle]?.recordedBuckets() ?? new Float64Array(0);
      const n = buckets.length / 2;
      if (n === 0) {
        throw new ERR_INVALID_ARG_VALUE('data', data, 'must not be empty');
      }
      const values = new Float64Array(n);
      const counts = new Float64Array(n);
      for (let i = 0; i < n; i++) {
        values[i] = buckets[2 * i];
        counts[i] = buckets[2 * i + 1];
      }
      return this.#createMapped(values, counts);
    }
    const values = copyNumbers(data, 'data');
    if (weights !== undefined) {
      if (interpolate) {
        throw new ERR_INVALID_ARG_VALUE(
          'options.interpolate', interpolate, 'must not be used with weights');
      }
      const copy = copyWeights(weights, 'options.weights');
      if (copy.length !== values.length) {
        throw new ERR_INVALID_ARG_VALUE(
          'options.weights', weights, `must have a length of ${values.length}`);
      }
      return this.#createMapped(values, copy);
    }
    if (interpolate) {
      TypedArrayPrototypeSort(values);
      for (let i = 1; i < values.length; i++) {
        const difference = values[i] - values[i - 1];
        if (difference > NumberMAX_VALUE) {
          throw new ERR_OUT_OF_RANGE(
            'the difference between neighboring values of data',
            `<= ${NumberMAX_VALUE}`, difference);
        }
      }
    }
    return this.#create(
      binding.kEmpirical, interpolate ? 1 : 0, values.length, 0, values);
  }

  #createMapped(values, weights) {
    const n = values.length;
    const table = new Float64Array(3 * n);
    TypedArrayPrototypeSet(table, createTable(weights));
    TypedArrayPrototypeSet(table, values, 2 * n);
    return this.#create(binding.kMapped, 0, n, 0, table);
  }

  // How often each category occurs in a number of trials.
  multinomial(trials, weights) {
    validateInteger(trials, 'trials', 0, 2 ** 50);
    const copy = copyWeights(weights);
    const n = copy.length;
    // The weight of each category and of all of those behind it, relative to
    // their sum. The second one is not 1 minus the first one, which would not be
    // accurate if it is tiny.
    const probabilities = new Float64Array(2 * n);
    let sum = 0;
    for (let i = n - 1; i >= 0; i--) {
      const rest = sum;
      sum += copy[i];
      if (sum > 0) {
        probabilities[2 * i] = copy[i] / sum;
        probabilities[2 * i + 1] = rest / sum;
      }
    }
    const generator = this.#createGenerator(
      binding.kMultinomial, trials, n, 0, probabilities);
    return new VectorSampler(
      kCreate, n, [generator],
      (row) => generator.multinomial(trials, row));
  }

  // Proportions, which add up to one.
  dirichlet(concentrations) {
    const alphas = copyNumbers(
      concentrations, 'concentrations', NumberMIN_VALUE);
    validateSum(alphas, 'concentrations');
    const n = alphas.length;
    let max = 0;
    for (let i = 0; i < n; i++) max = MathMax(max, alphas[i]);
    // Gamma values are too small for a double if an exponential value, which is
    // at most 73, divided by the shape exceeds 708. If that can happen to all of
    // them, their logarithms are needed.
    const useLogs = max < 0.125;
    // Only the ratios of tiny values matter. Their inverse could be infinite.
    for (; max < 2 ** -600; max *= 2 ** 400) {
      for (let i = 0; i < n; i++) alphas[i] *= 2 ** 400;
    }
    const kind = useLogs ? binding.kLogGamma : binding.kGamma;
    const samplers = [];
    for (let i = 0; i < n; i++) {
      ArrayPrototypePush(samplers, this.#create(kind, alphas[i], 1));
    }
    return new VectorSampler(kCreate, n, samplers, (row) => {
      let sum = 0;
      for (let i = 0; i < n; i++) {
        row[i] = samplers[i].sample();
        sum += row[i];
      }
      if (useLogs) {
        normalizeLogs(row);
      } else {
        for (let i = 0; i < n; i++) row[i] /= sum;
      }
    });
  }

  multivariateNormal(mean, covariance) {
    const offsets = copyNumbers(mean, 'mean');
    const n = offsets.length;
    const matrix = decompose(covariance, n);
    const normal = this.#create(binding.kNormal, 0, 1);
    const values = new Float64Array(n);
    return new VectorSampler(kCreate, n, [normal], (row) => {
      normal.fill(values);
      for (let i = 0; i < n; i++) {
        let sum = offsets[i];
        for (let j = 0; j <= i; j++) sum += matrix[i * n + j] * values[j];
        row[i] = sum;
      }
    });
  }
}

module.exports = {
  Permutation,
  Sampler,
  SeededRandom,
  VectorSampler,
};
