'use strict';

const {
  ArrayPrototypePush,
  ArrayPrototypeSlice,
  ArrayPrototypeSort,
  Float64Array,
  FunctionPrototypeCall,
  Int32Array,
  MapIteratorPrototypeNext,
  MapPrototypeEntries,
  MapPrototypeKeys,
  MapPrototypeValues,
  SafeMap,
  SafeSet,
  Set,
  SetIteratorPrototypeNext,
  SetPrototypeAdd,
  SetPrototypeValues,
  SymbolIterator,
} = require('./internal/primordials');

const {
  codes: {
    ERR_INVALID_STATE,
  },
} = require('./internal/errors');
const {
  validateFunction,
  validateInteger,
} = require('./internal/validators');
const {
  sortNumbers,
} = require('./internal/sort');
const {
  customInspectSymbol,
} = require('./internal/util');
const {
  allocateArray,
  defineMethodAlias,
  inspectEntries,
  kEntries,
  kValues,
  sameValueZero,
  setToStringTag,
  setupIteratorClass,
} = require('./internal/collections');

// An iterator over a Map that a structure uses, so that it follows the rules
// for Map iterators exactly, with its own Symbol.toStringTag.
function createMapIteratorClass(tag) {
  const MapWrapperIterator = class {
    #iterator;

    constructor(iterator) {
      this.#iterator = iterator;
    }

    next() {
      return MapIteratorPrototypeNext(this.#iterator);
    }
  };
  setupIteratorClass(MapWrapperIterator, tag);
  return MapWrapperIterator;
}

// MultiMap -------------------------------------------------------------------

// The values of one key, in the order they were added.
class Bucket {
  constructor(key, value) {
    this.key = key;
    // Not an empty array to push the value to, as V8 makes room for 17 values
    // when the first one is pushed.
    this.values = [value];
  }
}

// The values of a bucket whose key was deleted.
const kNoValues = [];

// Iteration visits the keys in the order they were first added (as a Map
// does), and the values of each key in the order they were added. It walks
// the buckets with an iterator of the Map that holds them, so it follows the
// rules for Map iterators for keys, and holds the index of the next value in
// the current bucket. Removing a value from a bucket moves the values after
// it, so iterators that are open have to know about it: each removal
// increments a version, and while any iterator is open, the MultiMap records
// each removal (the bucket and the index) in a log. An iterator remembers
// the version at its last step and, when it has changed, replays the log
// from there, decrementing its index for each removal before it in its
// bucket. The log grows up to kMaxLog entries; an iterator that is paused
// while more values than that are removed throws. Deleting a key empties its
// bucket, and clear() is recorded in the log, so an iterator does not visit
// the rest of a bucket that is gone.
const kInitialLog = 16;
const kMaxLog = 8192;
const kCleared = -1;

let multiMapState;
// The same for MultiMapIterator, for forEach().
let iteratorState;

class MultiMapIterator {
  #multiMap;
  #kind = 0;
  #buckets;
  #bucket;
  #index = 0;
  #version = 0;

  // Visits the buckets that the iterator `buckets` returns or, when that is
  // undefined, only `bucket`.
  constructor(multiMap, buckets, bucket, kind) {
    this.#multiMap = multiMap;
    this.#buckets = buckets;
    this.#bucket = bucket;
    this.#kind = kind;
    this.#version = multiMapState.open(multiMap);
  }

  // Moves to the next value and returns its bucket, or undefined when the
  // iterator is done.
  #advance() {
    const multiMap = this.#multiMap;
    if (multiMap === undefined) return undefined;
    let bucket = this.#bucket;
    let index = this.#index;
    const version = multiMapState.version(multiMap);
    if (version !== this.#version) {
      if (bucket !== undefined) {
        index = multiMapState.resume(multiMap, bucket, index, this.#version);
      }
      this.#version = version;
    }
    while (bucket === undefined || index >= bucket.values.length) {
      const buckets = this.#buckets;
      const result =
        buckets === undefined ? undefined : MapIteratorPrototypeNext(buckets);
      if (result === undefined || result.done) {
        this.#close();
        return undefined;
      }
      bucket = result.value;
      index = 0;
    }
    this.#bucket = bucket;
    this.#index = index + 1;
    return bucket;
  }

  #close() {
    const multiMap = this.#multiMap;
    if (multiMap !== undefined) {
      this.#multiMap = undefined;
      this.#bucket = undefined;
      multiMapState.close(multiMap);
    }
  }

  next() {
    const bucket = this.#advance();
    if (bucket === undefined) return { value: undefined, done: true };
    const value = bucket.values[this.#index - 1];
    return {
      value: this.#kind === kValues ? value : [bucket.key, value],
      done: false,
    };
  }

  return() {
    this.#close();
    return { value: undefined, done: true };
  }

  static {
    // Not __proto__: null, which would put the object in dictionary mode,
    // where V8 cannot inline the accessors.
    iteratorState = {
      advance: (iterator) => iterator.#advance(),
      close: (iterator) => iterator.#close(),
      value: (iterator, bucket) => bucket.values[iterator.#index - 1],
    };
  }
}

setupIteratorClass(MultiMapIterator, 'MultiMap Iterator');

class MultiMapKeyIterator {
  #buckets;

  constructor(buckets) {
    this.#buckets = buckets;
  }

  next() {
    const result = MapIteratorPrototypeNext(this.#buckets);
    if (result.done) return result;
    return { value: result.value.key, done: false };
  }
}

setupIteratorClass(MultiMapKeyIterator, 'MultiMap Iterator');

/**
 * A map from each key to a list of values. A key can have the same value
 * more than once. Keys are compared as by Map, and values with the
 * SameValueZero algorithm.
 */
class MultiMap {
  #buckets = new SafeMap();
  #size = 0;
  // See MultiMapIterator.
  #version = 0;
  #iterators = 0;
  #logBuckets;
  #logIndices;
  #logFrom = 0;

  /**
   * Creates a MultiMap that holds the [key, value] pairs of an iterable.
   * @param {Iterable<[any, any]>} iterable
   * @returns {MultiMap}
   */
  static from(iterable) {
    const multiMap = new MultiMap();
    for (const { 0: key, 1: value } of iterable) multiMap.add(key, value);
    return multiMap;
  }

  /**
   * The number of [key, value] pairs.
   * @type {number}
   */
  get size() {
    return this.#size;
  }

  /**
   * The number of distinct keys.
   * @type {number}
   */
  get keyCount() {
    return this.#buckets.size;
  }

  /**
   * Adds a value to the values of key, after the values it already has.
   * @param {any} key
   * @param {any} value
   * @returns {MultiMap} this
   */
  add(key, value) {
    const buckets = this.#buckets;
    let bucket = buckets.get(key);
    if (bucket === undefined) {
      if (key === 0) key = 0;  // Store -0 as 0, as Map does.
      bucket = new Bucket(key, value);
      buckets.set(key, bucket);
    } else {
      ArrayPrototypePush(bucket.values, value);
    }
    this.#size++;
    return this;
  }

  /**
   * @param {any} key
   * @returns {any[]} A new array of the values of key, in the order they
   *   were added. It is empty when key has no values.
   */
  get(key) {
    const bucket = this.#buckets.get(key);
    return bucket === undefined ? [] : ArrayPrototypeSlice(bucket.values);
  }

  /**
   * With one argument, returns whether key has any values. With two, returns
   * whether value is one of the values of key.
   * @param {any} key
   * @param {any} [value]
   * @returns {boolean}
   */
  has(key, value) {
    const bucket = this.#buckets.get(key);
    if (bucket === undefined) return false;
    if (arguments.length < 2) return true;
    return indexOf(bucket.values, value) !== -1;
  }

  /**
   * @param {any} key
   * @returns {number} The number of values of key.
   */
  count(key) {
    const bucket = this.#buckets.get(key);
    return bucket === undefined ? 0 : bucket.values.length;
  }

  /**
   * With one argument, removes key and all its values. With two, removes
   * the first (oldest) occurrence of value from the values of key, and
   * removes key when it has no values left.
   * @param {any} key
   * @param {any} [value]
   * @returns {boolean} Whether anything was removed.
   */
  delete(key, value) {
    const buckets = this.#buckets;
    const bucket = buckets.get(key);
    if (bucket === undefined) return false;
    const values = bucket.values;
    if (arguments.length >= 2 && values.length > 1) {
      const index = indexOf(values, value);
      if (index === -1) return false;
      for (let i = index + 1; i < values.length; i++) values[i - 1] = values[i];
      values.length--;
      this.#size--;
      const version = ++this.#version;
      if (this.#iterators !== 0) this.#record(version, bucket, index);
      return true;
    }
    if (arguments.length >= 2 && !sameValueZero(values[0], value)) {
      return false;
    }
    buckets.delete(key);
    this.#size -= values.length;
    bucket.values = kNoValues;
    return true;
  }

  /** Removes all keys and values. */
  clear() {
    this.#buckets.clear();
    this.#size = 0;
    const version = ++this.#version;
    if (this.#iterators !== 0) this.#record(version, undefined, kCleared);
  }

  #record(version, bucket, index) {
    let logBuckets = this.#logBuckets;
    let logIndices = this.#logIndices;
    if (logBuckets === undefined) {
      logBuckets = this.#logBuckets = allocateArray(kInitialLog);
      logIndices = this.#logIndices = new Int32Array(kInitialLog);
    } else if (version - logBuckets.length > this.#logFrom &&
               logBuckets.length < kMaxLog) {
      // The entry that would be overwritten may still be needed.
      const capacity = logBuckets.length;
      const grownBuckets = allocateArray(capacity * 2);
      const grownIndices = new Int32Array(capacity * 2);
      const mask = capacity - 1;
      const grownMask = capacity * 2 - 1;
      for (let v = version - capacity; v < version; v++) {
        grownBuckets[v & grownMask] = logBuckets[v & mask];
        grownIndices[v & grownMask] = logIndices[v & mask];
      }
      logBuckets = this.#logBuckets = grownBuckets;
      logIndices = this.#logIndices = grownIndices;
    }
    const entry = version & (logBuckets.length - 1);
    logBuckets[entry] = bucket;
    logIndices[entry] = index;
  }

  // Returns the index in bucket that an iterator whose next index was
  // `index` when it last saw the MultiMap at version `from` has now.
  #resume(bucket, index, from) {
    const version = this.#version;
    const logBuckets = this.#logBuckets;
    const capacity = logBuckets === undefined ? 0 : logBuckets.length;
    if (version - from > capacity) {
      throw new ERR_INVALID_STATE(
        'The MultiMap changed too much while an iterator was paused');
    }
    const logIndices = this.#logIndices;
    const mask = capacity - 1;
    for (let v = from + 1; v <= version; v++) {
      const removed = logIndices[v & mask];
      if (removed === kCleared) {
        // The bucket is gone; skip the rest of it.
        index = Infinity;
      } else if (logBuckets[v & mask] === bucket && removed < index) {
        index--;
      }
    }
    return index;
  }

  #open() {
    if (this.#iterators++ === 0) this.#logFrom = this.#version;
    return this.#version;
  }

  #close() {
    if (--this.#iterators === 0) {
      // Drop the log, which holds buckets.
      this.#logBuckets = undefined;
      this.#logIndices = undefined;
    }
  }

  /**
   * Calls callback(value, key, multiMap) for each [key, value] pair.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    const iterator = new MultiMapIterator(
      this, MapPrototypeValues(this.#buckets), undefined, kEntries);
    try {
      this.#forEach(callback, thisArg, iterator);
    } finally {
      iteratorState.close(iterator);
    }
  }

  // The loop of forEach(), kept apart from the try...finally so that, when V8
  // optimizes the first long call on stack replacement, the optimized code
  // does not include the finally block, which has no type feedback yet.
  #forEach(callback, thisArg, iterator) {
    let bucket;
    while ((bucket = iteratorState.advance(iterator)) !== undefined) {
      FunctionPrototypeCall(callback, thisArg,
                            iteratorState.value(iterator, bucket), bucket.key,
                            this);
    }
  }

  /** @returns {Iterator<any>} The distinct keys. */
  keys() {
    return new MultiMapKeyIterator(MapPrototypeValues(this.#buckets));
  }

  /** @returns {Iterator<any>} The values, grouped by key. */
  values() {
    return new MultiMapIterator(this, MapPrototypeValues(this.#buckets),
                                undefined, kValues);
  }

  /**
   * @param {any} key
   * @returns {Iterator<any>} The values of key, without copying them.
   */
  valuesOf(key) {
    return new MultiMapIterator(this, undefined, this.#buckets.get(key),
                                kValues);
  }

  /** @returns {Iterator<[any, any]>} The [key, value] pairs. */
  entries() {
    return new MultiMapIterator(this, MapPrototypeValues(this.#buckets),
                                undefined, kEntries);
  }

  [customInspectSymbol](depth, options, inspect) {
    const map = new SafeMap();
    this.#buckets.forEach((bucket, key) => {
      map.set(key, ArrayPrototypeSlice(bucket.values));
    });
    return inspectEntries('MultiMap', this.#size, map, depth, options,
                          inspect);
  }

  static {
    // Not __proto__: null, which would put the object in dictionary mode,
    // where V8 cannot inline the accessors.
    multiMapState = {
      open: (multiMap) => multiMap.#open(),
      close: (multiMap) => multiMap.#close(),
      version: (multiMap) => multiMap.#version,
      resume: (multiMap, bucket, index, from) =>
        multiMap.#resume(bucket, index, from),
    };
  }
}

defineMethodAlias(MultiMap, SymbolIterator, 'entries');
setToStringTag(MultiMap, 'MultiMap');

// Returns the index of the first value that is the same as value, as by
// SameValueZero, or -1.
function indexOf(values, value) {
  for (let i = 0; i < values.length; i++) {
    if (sameValueZero(values[i], value)) return i;
  }
  return -1;
}

// SetMultiMap ----------------------------------------------------------------

const SetMultiMapKeyIterator = createMapIteratorClass('SetMultiMap Iterator');

function copySet(set) {
  const copy = new Set();
  set.forEach((value) => {
    SetPrototypeAdd(copy, value);
  });
  return copy;
}

// Iteration walks the Map of Sets with the iterators of the Map and of each
// Set, which already handle changes. A Set whose key is deleted is emptied, so
// an iterator that is in it moves on. clear() does not empty every Set, but
// increments a count that tells iterators to leave the Set that they are in.
let clearsOf;

class SetMultiMapIterator {
  #setMultiMap;
  #kind = 0;
  #entries;
  #key;
  #values;
  #clears = 0;

  // Visits the [key, set] pairs that the iterator `entries` returns or, when
  // that is undefined, only `set`.
  constructor(setMultiMap, entries, set, kind) {
    this.#setMultiMap = setMultiMap;
    this.#kind = kind;
    this.#entries = entries;
    this.#values = set === undefined ? undefined : SetPrototypeValues(set);
    this.#clears = clearsOf(setMultiMap);
  }

  next() {
    const clears = clearsOf(this.#setMultiMap);
    if (clears !== this.#clears) {
      this.#clears = clears;
      this.#values = undefined;
    }
    for (;;) {
      const values = this.#values;
      if (values !== undefined) {
        const result = SetIteratorPrototypeNext(values);
        if (!result.done) {
          if (this.#kind === kEntries) {
            result.value = [this.#key, result.value];
          }
          return result;
        }
        this.#values = undefined;
      }
      const entries = this.#entries;
      if (entries === undefined) return { value: undefined, done: true };
      const result = MapIteratorPrototypeNext(entries);
      if (result.done) {
        this.#key = undefined;
        return result;
      }
      this.#key = result.value[0];
      this.#values = SetPrototypeValues(result.value[1]);
    }
  }
}

setupIteratorClass(SetMultiMapIterator, 'SetMultiMap Iterator');

/**
 * A map from each key to a set of values. A key has each value at most once.
 * Keys are compared as by Map, and values as by Set.
 */
class SetMultiMap {
  // A key is only present while its Set has values.
  #sets = new SafeMap();
  #size = 0;
  #clears = 0;

  /**
   * Creates a SetMultiMap that holds the [key, value] pairs of an iterable.
   * @param {Iterable<[any, any]>} iterable
   * @returns {SetMultiMap}
   */
  static from(iterable) {
    const setMultiMap = new SetMultiMap();
    for (const { 0: key, 1: value } of iterable) setMultiMap.add(key, value);
    return setMultiMap;
  }

  /**
   * The number of [key, value] pairs.
   * @type {number}
   */
  get size() {
    return this.#size;
  }

  /**
   * The number of distinct keys.
   * @type {number}
   */
  get keyCount() {
    return this.#sets.size;
  }

  /**
   * Adds a value to the values of key, unless key already has it.
   * @param {any} key
   * @param {any} value
   * @returns {SetMultiMap} this
   */
  add(key, value) {
    const sets = this.#sets;
    let set = sets.get(key);
    if (set === undefined) {
      set = new SafeSet();
      sets.set(key, set);
    }
    const size = set.size;
    set.add(value);
    if (set.size !== size) this.#size++;
    return this;
  }

  /**
   * @param {any} key
   * @returns {Set<any>} A new Set of the values of key, in the order they
   *   were added. It is empty when key has no values.
   */
  get(key) {
    const set = this.#sets.get(key);
    return set === undefined ? new Set() : copySet(set);
  }

  /**
   * With one argument, returns whether key has any values. With two, returns
   * whether value is one of the values of key.
   * @param {any} key
   * @param {any} [value]
   * @returns {boolean}
   */
  has(key, value) {
    const set = this.#sets.get(key);
    if (set === undefined) return false;
    return arguments.length < 2 || set.has(value);
  }

  /**
   * @param {any} key
   * @returns {number} The number of values of key.
   */
  count(key) {
    const set = this.#sets.get(key);
    return set === undefined ? 0 : set.size;
  }

  /**
   * With one argument, removes key and all its values. With two, removes
   * value from the values of key, and removes key when it has no values left.
   * @param {any} key
   * @param {any} [value]
   * @returns {boolean} Whether anything was removed.
   */
  delete(key, value) {
    const sets = this.#sets;
    const set = sets.get(key);
    if (set === undefined) return false;
    if (arguments.length < 2) {
      sets.delete(key);
      this.#size -= set.size;
      set.clear();  // For the iterators that are in it.
      return true;
    }
    if (!set.delete(value)) return false;
    this.#size--;
    if (set.size === 0) sets.delete(key);
    return true;
  }

  /** Removes all keys and values. */
  clear() {
    this.#sets.clear();
    this.#size = 0;
    this.#clears++;
  }

  /**
   * Calls callback(value, key, setMultiMap) for each [key, value] pair.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    const entries = MapPrototypeEntries(this.#sets);
    for (;;) {
      const entry = MapIteratorPrototypeNext(entries);
      if (entry.done) return;
      const { 0: key, 1: set } = entry.value;
      const values = SetPrototypeValues(set);
      const clears = this.#clears;
      while (clears === this.#clears) {
        const result = SetIteratorPrototypeNext(values);
        if (result.done) break;
        FunctionPrototypeCall(callback, thisArg, result.value, key, this);
      }
    }
  }

  /** @returns {Iterator<any>} The distinct keys. */
  keys() {
    return new SetMultiMapKeyIterator(MapPrototypeKeys(this.#sets));
  }

  /** @returns {Iterator<any>} The values, grouped by key. */
  values() {
    return new SetMultiMapIterator(this, MapPrototypeEntries(this.#sets),
                                   undefined, kValues);
  }

  /**
   * @param {any} key
   * @returns {Iterator<any>} The values of key, without copying them.
   */
  valuesOf(key) {
    return new SetMultiMapIterator(this, undefined, this.#sets.get(key),
                                   kValues);
  }

  /** @returns {Iterator<[any, any]>} The [key, value] pairs. */
  entries() {
    return new SetMultiMapIterator(this, MapPrototypeEntries(this.#sets),
                                   undefined, kEntries);
  }

  [customInspectSymbol](depth, options, inspect) {
    const map = new SafeMap();
    this.#sets.forEach((set, key) => {
      map.set(key, copySet(set));
    });
    return inspectEntries('SetMultiMap', this.#size, map, depth, options,
                          inspect);
  }

  static {
    clearsOf = (setMultiMap) => setMultiMap.#clears;
  }
}

defineMethodAlias(SetMultiMap, SymbolIterator, 'entries');
setToStringTag(SetMultiMap, 'SetMultiMap');

// BiMap ----------------------------------------------------------------------

const BiMapIterator = createMapIteratorClass('BiMap Iterator');

// Set while BiMap.prototype.inverse() constructs the inverse view of a BiMap.
let inverseOf;

/**
 * A one-to-one map: each key has one value and each value has one key, and
 * both can be looked up in constant time.
 */
class BiMap {
  #forward;
  #reverse;
  #inverse;

  constructor() {
    const biMap = inverseOf;
    if (biMap !== undefined) {
      inverseOf = undefined;
      this.#forward = biMap.#reverse;
      this.#reverse = biMap.#forward;
      this.#inverse = biMap;
    } else {
      this.#forward = new SafeMap();
      this.#reverse = new SafeMap();
    }
  }

  /**
   * Creates a BiMap that holds the [key, value] pairs of an iterable.
   * @param {Iterable<[any, any]>} iterable
   * @returns {BiMap}
   */
  static from(iterable) {
    const biMap = new BiMap();
    for (const { 0: key, 1: value } of iterable) biMap.set(key, value);
    return biMap;
  }

  /** @type {number} */
  get size() {
    return this.#forward.size;
  }

  /**
   * Pairs key with value. The pairing that key had and the pairing that
   * value had, if any, are removed first.
   * @param {any} key
   * @param {any} value
   * @returns {BiMap} this
   */
  set(key, value) {
    // As in a Map, store a key of -0 as 0. #reverse holds keys as values,
    // which a Map does not convert.
    if (key === 0) key = 0;
    const forward = this.#forward;
    const reverse = this.#reverse;
    const oldValue = forward.get(key);
    if (oldValue !== undefined || forward.has(key)) {
      if (sameValueZero(oldValue, value)) {
        forward.set(key, value);
        return this;
      }
      reverse.delete(oldValue);
    }
    const oldKey = reverse.get(value);
    if (oldKey !== undefined || reverse.has(value)) {
      forward.delete(oldKey);
    }
    forward.set(key, value);
    reverse.set(value, key);
    return this;
  }

  /**
   * @param {any} key
   * @returns {any} The value of key, or undefined.
   */
  get(key) {
    return this.#forward.get(key);
  }

  /**
   * @param {any} value
   * @returns {any} The key of value, or undefined.
   */
  getKey(value) {
    return this.#reverse.get(value);
  }

  /**
   * @param {any} key
   * @returns {boolean}
   */
  has(key) {
    return this.#forward.has(key);
  }

  /**
   * @param {any} value
   * @returns {boolean}
   */
  hasValue(value) {
    return this.#reverse.has(value);
  }

  /**
   * Removes key and its value.
   * @param {any} key
   * @returns {boolean} Whether key was present.
   */
  delete(key) {
    const forward = this.#forward;
    const value = forward.get(key);
    if (value === undefined && !forward.has(key)) return false;
    forward.delete(key);
    this.#reverse.delete(value);
    return true;
  }

  /**
   * Removes value and its key.
   * @param {any} value
   * @returns {boolean} Whether value was present.
   */
  deleteValue(value) {
    const reverse = this.#reverse;
    const key = reverse.get(value);
    if (key === undefined && !reverse.has(value)) return false;
    reverse.delete(value);
    this.#forward.delete(key);
    return true;
  }

  /** Removes all pairs. */
  clear() {
    this.#forward.clear();
    this.#reverse.clear();
  }

  /**
   * Returns a view of this BiMap with keys and values swapped. Changes to
   * either are visible in both. inverse().inverse() returns this.
   * @returns {BiMap}
   */
  inverse() {
    let inverse = this.#inverse;
    if (inverse === undefined) {
      inverseOf = this;
      inverse = new BiMap();
      this.#inverse = inverse;
    }
    return inverse;
  }

  /**
   * Calls callback(value, key, biMap) for each pair.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    this.#forward.forEach((value, key) => {
      FunctionPrototypeCall(callback, thisArg, value, key, this);
    });
  }

  /** @returns {Iterator<any>} The keys. */
  keys() {
    return new BiMapIterator(MapPrototypeKeys(this.#forward));
  }

  /** @returns {Iterator<any>} The values. */
  values() {
    return new BiMapIterator(MapPrototypeValues(this.#forward));
  }

  /** @returns {Iterator<[any, any]>} The [key, value] pairs. */
  entries() {
    return new BiMapIterator(MapPrototypeEntries(this.#forward));
  }

  [customInspectSymbol](depth, options, inspect) {
    const map = new SafeMap();
    this.#forward.forEach((value, key) => {
      map.set(key, value);
    });
    return inspectEntries('BiMap', this.size, map, depth, options, inspect);
  }
}

defineMethodAlias(BiMap, SymbolIterator, 'entries');
setToStringTag(BiMap, 'BiMap');

// Counter --------------------------------------------------------------------

// Counters with fewer keys than this are sorted with Array.prototype.sort(),
// which is faster for a few keys as it does not allocate typed arrays.
const kMinSortNumbers = 64;

function compareEntries(a, b) {
  return b[1] - a[1];
}

// Returns the [key, count] pairs of counts from the highest count to the
// lowest, and pairs with the same count in the order of counts.
function sortedEntries(counts) {
  const size = counts.size;
  const entries = [];
  if (size < kMinSortNumbers) {
    counts.forEach((count, key) => {
      ArrayPrototypePush(entries, [key, count]);
    });
    // The sort is stable, so equal counts stay in insertion order.
    return ArrayPrototypeSort(entries, compareEntries);
  }
  const keys = [];
  const negatedCounts = [];
  counts.forEach((count, key) => {
    ArrayPrototypePush(keys, key);
    ArrayPrototypePush(negatedCounts, -count);
  });
  const order = sortNumbers(negatedCounts, size);
  for (let i = 0; i < size; i++) {
    const index = order[i];
    ArrayPrototypePush(entries, [keys[index], -negatedCounts[index]]);
  }
  return entries;
}

// A binary min-heap of [key, count, order] items, stored as parallel arrays,
// for Counter.prototype.mostCommon(). The root is the worst item: the one
// with the lowest count and, of those, the one added last (highest order).
class Heap {
  constructor(capacity) {
    this.keys = allocateArray(capacity);
    this.counts = new Float64Array(capacity);
    this.orders = new Float64Array(capacity);
    this.length = 0;
  }

  // Whether the item at i is worse than count and order.
  #worse(i, count, order) {
    const c = this.counts[i];
    return c < count || (c === count && this.orders[i] > order);
  }

  #move(to, from) {
    this.keys[to] = this.keys[from];
    this.counts[to] = this.counts[from];
    this.orders[to] = this.orders[from];
  }

  #put(i, key, count, order) {
    this.keys[i] = key;
    this.counts[i] = count;
    this.orders[i] = order;
  }

  push(key, count, order) {
    let i = this.length++;
    while (i > 0) {
      const parent = (i - 1) >> 1;
      // Stop when the parent is worse than the new item.
      if (this.#worse(parent, count, order)) break;
      this.#move(i, parent);
      i = parent;
    }
    this.#put(i, key, count, order);
  }

  // Replaces the root and sifts the new item down.
  replaceRoot(key, count, order) {
    const length = this.length;
    let i = 0;
    for (;;) {
      let child = 2 * i + 1;
      if (child >= length) break;
      if (child + 1 < length &&
          this.#worse(child + 1, this.counts[child], this.orders[child])) {
        child++;
      }
      // Stop when the new item is worse than the worst child.
      if (!this.#worse(child, count, order)) break;
      this.#move(i, child);
      i = child;
    }
    this.#put(i, key, count, order);
  }

  pop() {
    const last = --this.length;
    if (last > 0) {
      const key = this.keys[last];
      const count = this.counts[last];
      const order = this.orders[last];
      this.keys[last] = undefined;
      this.replaceRoot(key, count, order);
    } else {
      this.keys[0] = undefined;
    }
  }
}


const CounterIterator = createMapIteratorClass('Counter Iterator');

function validateCount(count) {
  validateInteger(count, 'count', 0);
}

/**
 * A multiset: counts how many times each key was added.
 */
class Counter {
  #counts = new SafeMap();
  #total = 0;

  /**
   * Creates a Counter that counts the items of an iterable.
   * @param {Iterable<any>} iterable
   * @returns {Counter}
   */
  static from(iterable) {
    const counter = new Counter();
    for (const key of iterable) counter.add(key);
    return counter;
  }

  /**
   * The number of distinct keys.
   * @type {number}
   */
  get size() {
    return this.#counts.size;
  }

  /**
   * The sum of the counts of all keys.
   * @type {number}
   */
  get total() {
    return this.#total;
  }

  /**
   * Adds count to the count of key.
   * @param {any} key
   * @param {number} [count]
   * @returns {number} The new count of key.
   */
  add(key, count = 1) {
    if (count !== 1) validateCount(count);
    const counts = this.#counts;
    const current = counts.get(key);
    if (current === undefined) {
      if (count === 0) return 0;
      counts.set(key, count);
      this.#total += count;
      return count;
    }
    const updated = current + count;
    counts.set(key, updated);
    this.#total += count;
    return updated;
  }

  /**
   * @param {any} key
   * @returns {number} The count of key, 0 when it is absent.
   */
  count(key) {
    return this.#counts.get(key) ?? 0;
  }

  /**
   * @param {any} key
   * @returns {boolean} Whether key has a count.
   */
  has(key) {
    return this.#counts.has(key);
  }

  /**
   * Without count, removes key. With count, subtracts count from the count
   * of key, and removes key when its count reaches 0.
   * @param {any} key
   * @param {number} [count]
   * @returns {boolean} Whether key was present.
   */
  delete(key, count) {
    const counts = this.#counts;
    const current = counts.get(key);
    if (count !== undefined) validateCount(count);
    if (current === undefined) return false;
    if (count === undefined || count >= current) {
      counts.delete(key);
      this.#total -= current;
    } else {
      counts.set(key, current - count);
      this.#total -= count;
    }
    return true;
  }

  /** Removes all keys. */
  clear() {
    this.#counts.clear();
    this.#total = 0;
  }

  /**
   * Returns the n keys with the highest counts, as [key, count] pairs from
   * the highest count to the lowest. Keys with the same count are in
   * iteration order. Takes O(size * log(n)) time.
   * @param {number} [n] Defaults to all keys.
   * @returns {Array<[any, number]>}
   */
  mostCommon(n) {
    const counts = this.#counts;
    const size = counts.size;
    if (n === undefined) {
      n = size;
    } else {
      validateInteger(n, 'n', 0);
    }
    if (n >= size) return sortedEntries(counts);
    if (n === 0) return [];
    // A heap of the n best keys seen so far, with the worst at the root. Of
    // two keys with the same count, the one added later is worse.
    const heap = new Heap(n);
    let order = 0;
    counts.forEach((count, key) => {
      if (heap.length < n) {
        heap.push(key, count, order);
      } else if (count > heap.counts[0]) {
        heap.replaceRoot(key, count, order);
      }
      order++;
    });
    const result = allocateArray(n);
    for (let i = n - 1; i >= 0; i--) {
      result[i] = [heap.keys[0], heap.counts[0]];
      heap.pop();
    }
    return result;
  }

  /**
   * Calls callback(count, key, counter) for each key.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    this.#counts.forEach((count, key) => {
      FunctionPrototypeCall(callback, thisArg, count, key, this);
    });
  }

  /** @returns {Iterator<any>} The keys. */
  keys() {
    return new CounterIterator(MapPrototypeKeys(this.#counts));
  }

  /** @returns {Iterator<number>} The counts. */
  values() {
    return new CounterIterator(MapPrototypeValues(this.#counts));
  }

  /** @returns {Iterator<[any, number]>} The [key, count] pairs. */
  entries() {
    return new CounterIterator(MapPrototypeEntries(this.#counts));
  }

  [customInspectSymbol](depth, options, inspect) {
    const map = new SafeMap();
    this.#counts.forEach((count, key) => {
      map.set(key, count);
    });
    return inspectEntries('Counter', this.size, map, depth, options, inspect);
  }
}

defineMethodAlias(Counter, SymbolIterator, 'entries');
setToStringTag(Counter, 'Counter');

// KeyIndex -------------------------------------------------------------------

const KeyIndexIterator = createMapIteratorClass('KeyIndex Iterator');

/**
 * Gives each distinct key an integer: 0 to the first one, 1 to the second, and
 * so on. Keys can't be removed, so the integers never change and leave no gaps,
 * and can be used as indices into arrays.
 */
class KeyIndex {
  // The entries of the map are in order of index, as none is ever removed.
  #indices = new SafeMap();
  #keys = [];

  /**
   * Creates a KeyIndex that holds the keys of an iterable.
   * @param {Iterable<any>} iterable
   * @returns {KeyIndex}
   */
  static from(iterable) {
    const keyIndex = new KeyIndex();
    for (const key of iterable) keyIndex.add(key);
    return keyIndex;
  }

  /**
   * The number of keys, which is also the index that the next new key gets.
   * @type {number}
   */
  get size() {
    return this.#keys.length;
  }

  /**
   * Adds key, unless it is present.
   * @param {any} key
   * @returns {number} The index of key.
   */
  add(key) {
    const existing = this.#indices.get(key);
    if (existing !== undefined) return existing;
    const keys = this.#keys;
    const index = keys.length;
    // As in a Map, a key of -0 is stored as 0.
    if (key === 0) key = 0;
    // First, as this throws when the map is full.
    this.#indices.set(key, index);
    ArrayPrototypePush(keys, key);
    return index;
  }

  /**
   * @param {any} key
   * @returns {number} The index of key, or -1 when it is absent.
   */
  indexOf(key) {
    return this.#indices.get(key) ?? -1;
  }

  /**
   * @param {number} index
   * @returns {any} The key with that index, or undefined when there is none.
   */
  keyOf(index) {
    validateInteger(index, 'index');
    const keys = this.#keys;
    return index >= 0 && index < keys.length ? keys[index] : undefined;
  }

  /**
   * @param {any} key
   * @returns {boolean}
   */
  has(key) {
    return this.#indices.has(key);
  }

  /**
   * Calls callback(index, key, keyIndex) for each key, in order of index.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    this.#indices.forEach((index, key) => {
      FunctionPrototypeCall(callback, thisArg, index, key, this);
    });
  }

  /** @returns {Iterator<any>} The keys, in order of index. */
  keys() {
    return new KeyIndexIterator(MapPrototypeKeys(this.#indices));
  }

  /** @returns {Iterator<number>} The indices, in ascending order. */
  values() {
    return new KeyIndexIterator(MapPrototypeValues(this.#indices));
  }

  /** @returns {Iterator<[any, number]>} The [key, index] pairs, in order. */
  entries() {
    return new KeyIndexIterator(MapPrototypeEntries(this.#indices));
  }

  [customInspectSymbol](depth, options, inspect) {
    const map = new SafeMap();
    this.#indices.forEach((index, key) => {
      map.set(key, index);
    });
    return inspectEntries('KeyIndex', this.size, map, depth, options, inspect);
  }
}

defineMethodAlias(KeyIndex, SymbolIterator, 'entries');
setToStringTag(KeyIndex, 'KeyIndex');

module.exports = {
  BiMap,
  Counter,
  KeyIndex,
  MultiMap,
  SetMultiMap,
};
