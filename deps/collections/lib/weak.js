'use strict';

const {
  ArrayPrototypePush,
  FunctionPrototypeCall,
  MapIteratorPrototypeNext,
  MapPrototypeValues,
  SafeFinalizationRegistry,
  SafeMap,
  SafeSet,
  SafeWeakMap,
  SafeWeakRef,
  SetIteratorPrototypeNext,
  SetPrototypeValues,
  SymbolIterator,
  SymbolKeyFor,
} = require('./internal/primordials');

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
  },
} = require('./internal/errors');
const {
  validateFunction,
} = require('./internal/validators');
const {
  customInspectSymbol,
} = require('./internal/util');
const {
  defineMethodAlias,
  inspectEntries,
  inspectStructure,
  kEntries,
  kKeys,
  kValues,
  setToStringTag,
  setupIteratorClass,
} = require('./internal/collections');

// Both classes hold a WeakRef to each value in a Map or a Set, and register the
// value with a FinalizationRegistry, whose callback removes the WeakRef some
// time after the value has been collected. Two things need care:
//
// - By then, the key can have another value. So the callback gets the WeakRef,
//   and only removes that one.
// - A registration takes memory until its value has been collected. So it is
//   undone, with the WeakRef as its token, when the value is removed or
//   replaced. Otherwise, a value that lives long would collect registrations
//   each time that it is added and removed again.
//
// The registry only refers to the values weakly, and nothing but the structure
// refers to the registry, so a structure can be collected before its values.
//
// Until its registration has been processed, a WeakRef without a value stays in
// the Map or the Set. No method lets that be observed: such an entry is absent.
//
// A WeakRef keeps its value alive until the current job ends when it is created
// and whenever its value is read. So no value can be collected in the middle of
// a method, and iterators need not hold on to anything.

function validateWeakTarget(value) {
  if (typeof value === 'object' ? value !== null : typeof value === 'function') {
    return;
  }
  if (typeof value !== 'symbol') {
    throw new ERR_INVALID_ARG_TYPE('value', ['Object', 'Function', 'symbol'],
                                   value);
  }
  // Symbol.for() can return these again at any time.
  if (SymbolKeyFor(value) !== undefined) {
    throw new ERR_INVALID_ARG_VALUE('value', value,
                                    'must not be a registered symbol');
  }
}

// WeakValueMap ---------------------------------------------------------------

class KeyedWeakRef extends SafeWeakRef {
  constructor(value, key) {
    super(value);
    this.key = key;
  }
}

// Goes through a Map of KeyedWeakRefs with one of its own iterators, so it
// follows the rules for Map iterators exactly.
class WeakValueMapIterator {
  #iterator;
  #kind = 0;

  constructor(refs, kind) {
    this.#iterator = MapPrototypeValues(refs);
    this.#kind = kind;
  }

  next() {
    for (;;) {
      const { done, value: ref } = MapIteratorPrototypeNext(this.#iterator);
      if (done) return { value: undefined, done: true };
      const value = ref.deref();
      if (value === undefined) continue;
      switch (this.#kind) {
        case kKeys: return { value: ref.key, done: false };
        case kValues: return { value, done: false };
        default: return { value: [ref.key, value], done: false };
      }
    }
  }
}

setupIteratorClass(WeakValueMapIterator, 'WeakValueMap Iterator');

/**
 * A map that does not keep its values alive. An entry is gone once its value
 * has been garbage collected.
 */
class WeakValueMap {
  #refs = new SafeMap(); // key -> KeyedWeakRef
  #registry;

  /**
   * Creates a WeakValueMap that holds the [key, value] pairs of an iterable.
   * @param {Iterable<[any, object|symbol]>} iterable
   * @returns {WeakValueMap}
   */
  static from(iterable) {
    const map = new WeakValueMap();
    for (const { 0: key, 1: value } of iterable) map.set(key, value);
    return map;
  }

  #createRegistry() {
    const refs = this.#refs;
    return new SafeFinalizationRegistry((ref) => {
      if (refs.get(ref.key) === ref) refs.delete(ref.key);
    });
  }

  /**
   * @param {any} key
   * @param {object|symbol} value
   * @returns {WeakValueMap} this
   */
  set(key, value) {
    validateWeakTarget(value);
    // As in a Map, a key of -0 is stored as 0.
    if (key === 0) key = 0;
    const refs = this.#refs;
    const registry = this.#registry ??= this.#createRegistry();
    const existing = refs.get(key);
    if (existing !== undefined) {
      const current = existing.deref();
      if (current === value) return this;
      registry.unregister(existing);
      // The key is absent, and goes last, as it would if the callback had been
      // called already.
      if (current === undefined) refs.delete(key);
    }
    const ref = new KeyedWeakRef(value, key);
    refs.set(key, ref);
    registry.register(value, ref, ref);
    return this;
  }

  /**
   * @param {any} key
   * @returns {object|symbol|undefined} The value of key, or undefined when it
   *   is absent or has been collected.
   */
  get(key) {
    return this.#refs.get(key)?.deref();
  }

  /**
   * @param {any} key
   * @returns {boolean} Whether key has a value that has not been collected.
   */
  has(key) {
    return this.#refs.get(key)?.deref() !== undefined;
  }

  /**
   * @param {any} key
   * @returns {boolean} Whether key had a value that has not been collected.
   */
  delete(key) {
    const refs = this.#refs;
    const ref = refs.get(key);
    if (ref === undefined) return false;
    refs.delete(key);
    this.#registry.unregister(ref);
    return ref.deref() !== undefined;
  }

  /** Removes all entries. */
  clear() {
    this.#refs.clear();
    // This drops all registrations.
    this.#registry = undefined;
  }

  /**
   * Counts the entries whose values have not been collected, in time
   * proportional to the number of entries. The result is exact until the
   * current job ends, unless the map is changed.
   * @returns {number}
   */
  count() {
    let count = 0;
    this.#refs.forEach((ref) => {
      if (ref.deref() !== undefined) count++;
    });
    return count;
  }

  /**
   * Calls callback(value, key, map) for each entry.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    this.#refs.forEach((ref) => {
      const value = ref.deref();
      if (value !== undefined) {
        FunctionPrototypeCall(callback, thisArg, value, ref.key, this);
      }
    });
  }

  /** @returns {Iterator<any>} The keys. */
  keys() {
    return new WeakValueMapIterator(this.#refs, kKeys);
  }

  /** @returns {Iterator<object|symbol>} The values. */
  values() {
    return new WeakValueMapIterator(this.#refs, kValues);
  }

  /** @returns {Iterator<[any, object|symbol]>} The [key, value] pairs. */
  entries() {
    return new WeakValueMapIterator(this.#refs, kEntries);
  }

  [customInspectSymbol](depth, options, inspect) {
    const map = new SafeMap();
    this.forEach((value, key) => {
      map.set(key, value);
    });
    return inspectEntries('WeakValueMap', map.size, map, depth, options,
                          inspect);
  }
}

defineMethodAlias(WeakValueMap, SymbolIterator, 'entries');
setToStringTag(WeakValueMap, 'WeakValueMap');

// IterableWeakSet ------------------------------------------------------------

class IterableWeakSetIterator {
  #iterator;
  #kind = 0;

  constructor(refs, kind) {
    this.#iterator = SetPrototypeValues(refs);
    this.#kind = kind;
  }

  next() {
    for (;;) {
      const { done, value: ref } = SetIteratorPrototypeNext(this.#iterator);
      if (done) return { value: undefined, done: true };
      const value = ref.deref();
      if (value === undefined) continue;
      return {
        value: this.#kind === kEntries ? [value, value] : value,
        done: false,
      };
    }
  }
}

setupIteratorClass(IterableWeakSetIterator, 'IterableWeakSet Iterator');

/**
 * A set that does not keep its values alive, as a WeakSet, and that can be
 * iterated over.
 */
class IterableWeakSet {
  #refs = new SafeSet(); // The WeakRefs, in insertion order.
  #refOf = new SafeWeakMap(); // value -> its WeakRef in #refs
  #registry;

  /**
   * Creates an IterableWeakSet that holds the values of an iterable.
   * @param {Iterable<object|symbol>} iterable
   * @returns {IterableWeakSet}
   */
  static from(iterable) {
    const set = new IterableWeakSet();
    for (const value of iterable) set.add(value);
    return set;
  }

  #createRegistry() {
    const refs = this.#refs;
    return new SafeFinalizationRegistry((ref) => {
      refs.delete(ref);
    });
  }

  /**
   * @param {object|symbol} value
   * @returns {IterableWeakSet} this
   */
  add(value) {
    validateWeakTarget(value);
    if (this.#refOf.has(value)) return this;
    const ref = new SafeWeakRef(value);
    this.#refOf.set(value, ref);
    this.#refs.add(ref);
    this.#registry ??= this.#createRegistry();
    this.#registry.register(value, ref, ref);
    return this;
  }

  /**
   * @param {any} value
   * @returns {boolean}
   */
  has(value) {
    return this.#refOf.has(value);
  }

  /**
   * @param {any} value
   * @returns {boolean} Whether value was in the set.
   */
  delete(value) {
    const ref = this.#refOf.get(value);
    if (ref === undefined) return false;
    this.#refOf.delete(value);
    this.#refs.delete(ref);
    this.#registry.unregister(ref);
    return true;
  }

  /** Removes all values. */
  clear() {
    this.#refs.clear();
    this.#refOf = new SafeWeakMap();
    // This drops all registrations.
    this.#registry = undefined;
  }

  /**
   * Counts the values that have not been collected, in time proportional to
   * their number. The result is exact until the current job ends, unless the
   * set is changed.
   * @returns {number}
   */
  count() {
    let count = 0;
    this.#refs.forEach((ref) => {
      if (ref.deref() !== undefined) count++;
    });
    return count;
  }

  /**
   * Calls callback(value, value, set) for each value.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    this.#refs.forEach((ref) => {
      const value = ref.deref();
      if (value !== undefined) {
        FunctionPrototypeCall(callback, thisArg, value, value, this);
      }
    });
  }

  /** @returns {Iterator<object|symbol>} The values. */
  values() {
    return new IterableWeakSetIterator(this.#refs, kValues);
  }

  /** @returns {Iterator<[object|symbol, object|symbol]>} [value, value] pairs. */
  entries() {
    return new IterableWeakSetIterator(this.#refs, kEntries);
  }

  [customInspectSymbol](depth, options, inspect) {
    const array = [];
    this.forEach((value) => {
      ArrayPrototypePush(array, value);
    });
    return inspectStructure('IterableWeakSet', array.length, array, depth,
                            options, inspect);
  }
}

defineMethodAlias(IterableWeakSet, 'keys', 'values');
defineMethodAlias(IterableWeakSet, SymbolIterator, 'values');
setToStringTag(IterableWeakSet, 'IterableWeakSet');

module.exports = {
  IterableWeakSet,
  WeakValueMap,
};
