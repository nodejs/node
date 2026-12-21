'use strict';

// Shared helpers for the node:collections/* modules.

const {
  Array,
  IteratorPrototype,
  MathClz32,
  NumberIsNaN,
  ObjectDefineProperty,
  ObjectSetPrototypeOf,
  StringPrototypeIndexOf,
  StringPrototypeSlice,
  SymbolToStringTag,
} = require('./primordials');

const kMaxPowerOfTwo = 2 ** 30;

/**
 * Returns the smallest power of two that is >= n, for 1 <= n <= 2 ** 30.
 * @param {number} n
 * @returns {number}
 */
function nextPowerOfTwo(n) {
  if (n <= 1) return 1;
  // 1 << k, unlike 2 ** k, is a small integer, so fields that hold the result
  // keep the Smi representation.
  return 1 << (32 - MathClz32(n - 1));
}

/**
 * Returns an array of length n filled with undefined, so that reading any
 * index below n never finds a hole. Preallocating and then storing is faster
 * than growing an empty array with ArrayPrototypePush().
 *
 * The array is made to hold tagged values before it is filled. V8 can keep
 * undefined in an array of unboxed doubles, so an array filled only with
 * undefined and then given numbers would store them unboxed, and each number
 * read back out of it, to be returned or passed to a callback, would have to
 * be boxed again. Structures hand their values back far more often than not.
 * @param {number} n
 * @returns {any[]}
 */
function allocateArray(n) {
  const array = new Array(n);
  if (n !== 0) array[0] = null;
  for (let i = 0; i < n; i++) array[i] = undefined;
  return array;
}

/**
 * Compares two values with the SameValueZero algorithm, as Map and Set do.
 * @param {any} a
 * @param {any} b
 * @returns {boolean}
 */
function sameValueZero(a, b) {
  return a === b || (NumberIsNaN(a) && NumberIsNaN(b));
}

/**
 * Makes instances of an iterator class inherit from %IteratorPrototype%, so
 * that they are iterable and have the iterator helpers, and gives them a
 * Symbol.toStringTag, like the built-in Map and Set iterators.
 * @param {Function} IteratorClass
 * @param {string} tag
 */
function setupIteratorClass(IteratorClass, tag) {
  ObjectSetPrototypeOf(IteratorClass.prototype, IteratorPrototype);
  ObjectDefineProperty(IteratorClass.prototype, SymbolToStringTag, {
    __proto__: null,
    value: tag,
    configurable: true,
    enumerable: false,
    writable: false,
  });
}

/**
 * Defines a non-enumerable alias for a method, as for Map.prototype.keys and
 * Map.prototype[Symbol.iterator].
 * @param {Function} Class
 * @param {string|symbol} alias
 * @param {string} name
 */
function defineMethodAlias(Class, alias, name) {
  ObjectDefineProperty(Class.prototype, alias, {
    __proto__: null,
    value: Class.prototype[name],
    configurable: true,
    enumerable: false,
    writable: true,
  });
}

/**
 * Defines a read-only Symbol.toStringTag on a structure class prototype.
 * @param {Function} Class
 * @param {string} tag
 */
function setToStringTag(Class, tag) {
  ObjectDefineProperty(Class.prototype, SymbolToStringTag, {
    __proto__: null,
    value: tag,
    configurable: true,
    enumerable: false,
    writable: false,
  });
}

/**
 * Formats a structure as `Name(size) [ ... ]` for util.inspect().
 * @param {string} name
 * @param {number} size
 * @param {any[]} array The items to show.
 * @param {number} depth
 * @param {object} options
 * @param {Function} inspect
 * @returns {string}
 */
function inspectStructure(name, size, array, depth, options, inspect) {
  if (depth < 0) return options.stylize(`[${name}]`, 'special');
  const opts = {
    ...options,
    depth: options.depth == null ? null : options.depth - 1,
  };
  return `${name}(${size}) ${inspect(array, opts)}`;
}

/**
 * Formats the entries of a Map that holds what a structure holds, as
 * `Name(size) { key => value, ... }`, for util.inspect().
 * @param {string} name
 * @param {number} size
 * @param {Map} map
 * @param {number} depth
 * @param {object} options
 * @param {Function} inspect
 * @returns {string}
 */
function inspectEntries(name, size, map, depth, options, inspect) {
  if (depth < 0) return options.stylize(`[${name}]`, 'special');
  const opts = {
    ...options,
    depth: options.depth == null ? null : options.depth - 1,
  };
  // The map is formatted as `SafeMap(n) [Map] { ... }`. Keep the part in
  // braces.
  const formatted = inspect(map, opts);
  return `${name}(${size}) ` +
    StringPrototypeSlice(formatted, StringPrototypeIndexOf(formatted, '{'));
}

// Iterator kinds, as used by Map.prototype.keys(), values() and entries().
const kKeys = 0;
const kValues = 1;
const kEntries = 2;

module.exports = {
  allocateArray,
  defineMethodAlias,
  inspectEntries,
  inspectStructure,
  kEntries,
  kKeys,
  kMaxPowerOfTwo,
  kValues,
  nextPowerOfTwo,
  sameValueZero,
  setToStringTag,
  setupIteratorClass,
};
