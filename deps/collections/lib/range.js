'use strict';

const {
  ArrayPrototypePush,
  Float64Array,
  FunctionPrototypeCall,
  MathClz32,
  NumberIsNaN,
  SymbolIterator,
  TypedArrayPrototypeFill,
  TypedArrayPrototypeSlice,
} = require('./internal/primordials');

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
    ERR_OUT_OF_RANGE,
  },
} = require('./internal/errors');
const {
  validateFunction,
  validateInteger,
  validateObject,
  validateOneOf,
} = require('./internal/validators');
const {
  customInspectSymbol,
  kEmptyObject,
} = require('./internal/util');
const {
  defineMethodAlias,
  inspectStructure,
  kEntries,
  kKeys,
  kMaxPowerOfTwo,
  kValues,
  setToStringTag,
  setupIteratorClass,
} = require('./internal/collections');
const {
  IntervalTree,
  RangeSet,
} = require('./internal/intervals');
const {
  BigIntIntervalTree,
  BigIntRangeSet,
} = require('./internal/intervals_bigint');

// Shared helpers.

function validateSize(size, name) {
  validateInteger(size, name, 0, kMaxPowerOfTwo);
}

// The slow path of the index checks below: throws the error for an index that
// is not an integer from 0 to max.
function throwIndex(name, value, max) {
  validateInteger(value, name);
  throw new ERR_OUT_OF_RANGE(name, `>= 0 && <= ${max}`, value);
}

// For a number, (x >>> 0) === x is false unless it is an integer from 0 to
// 2 ** 32 - 1.
function isUint32(value) {
  return typeof value === 'number' && (value >>> 0) === value;
}

// Checks that index is an integer from 0 to size - 1.
function checkIndex(index, size) {
  if (!isUint32(index) || index >= size) {
    throwIndex('index', index, size - 1);
  }
}

// Checks that 0 <= start <= end <= size.
function checkRange(start, end, size) {
  if (!isUint32(end) || end > size) throwIndex('end', end, size);
  if (!isUint32(start) || start > end) throwIndex('start', start, end);
}

function validateFinite(value, name) {
  if (typeof value !== 'number') {
    throw new ERR_INVALID_ARG_TYPE(name, 'number', value);
  }
  // value - value is NaN for NaN and the infinities.
  if (value - value !== 0) {
    throw new ERR_OUT_OF_RANGE(name, 'a finite number', value);
  }
}

function validateNotNaN(value, name) {
  if (typeof value !== 'number') {
    throw new ERR_INVALID_ARG_TYPE(name, 'number', value);
  }
  if (NumberIsNaN(value)) {
    throw new ERR_INVALID_ARG_VALUE(name, value, 'must not be NaN');
  }
}

function filledArray(n, value) {
  const array = [];
  for (let i = 0; i < n; i++) ArrayPrototypePush(array, value);
  return array;
}

// Iterates over the items of a structure with a fixed number of items that
// are addressed by index: FenwickTree and the segment trees. Their size never
// changes, so following the rules for Map iterators only means reading each
// item when it is reached, which makes iterators see updates to items they
// have not reached yet.
class IndexedIterator {
  #structure;
  #state;
  #kind = 0;
  #index = 0;

  constructor(structure, state, kind) {
    this.#structure = structure;
    this.#state = state;
    this.#kind = kind;
  }

  next() {
    const structure = this.#structure;
    if (structure === undefined) {
      return { value: undefined, done: true };
    }
    const index = this.#index;
    const state = this.#state;
    if (index >= state.size(structure)) {
      this.#structure = undefined;
      return { value: undefined, done: true };
    }
    this.#index = index + 1;
    let value;
    if (this.#kind === kValues) {
      value = state.value(structure, index);
    } else if (this.#kind === kKeys) {
      value = index;
    } else {
      value = [index, state.value(structure, index)];
    }
    return { value, done: false };
  }
}

setupIteratorClass(IndexedIterator, 'Range Iterator');

function indexedForEach(structure, state, callback, thisArg) {
  validateFunction(callback, 'callback');
  for (let i = 0; i < state.size(structure); i++) {
    FunctionPrototypeCall(callback, thisArg, state.value(structure, i), i,
                          structure);
  }
}

// Returns the largest power of two that is <= n, or 0 when n is 0.
function highestPowerOfTwo(n) {
  return n === 0 ? 0 : 2 ** (31 - MathClz32(n));
}

let fenwickTreeState;

// Loops over the input of a static from() are kept in functions of their own.
// When V8 optimizes the first long call on stack replacement, the optimized
// code would otherwise include the code after the loop, which has no type
// feedback yet, and deoptimize there on every later call.
function collectFinite(iterable) {
  const array = [];
  for (const value of iterable) {
    validateFinite(value, 'value');
    array[array.length] = value;
  }
  return array;
}

function collect(iterable) {
  const array = [];
  for (const value of iterable) array[array.length] = value;
  return array;
}

function collectNotNaN(iterable) {
  const array = [];
  for (const value of iterable) {
    validateNotNaN(value, 'value');
    array[array.length] = value;
  }
  return array;
}

// Copies the n leaves of a segment tree into tree[n..2n).
function copyLeaves(tree, array, n) {
  for (let i = 0; i < n; i++) tree[n + i] = array[i];
}

function combineLevels(tree, n, combine) {
  for (let i = n - 1; i > 0; i--) {
    tree[i] = combine(tree[2 * i], tree[2 * i + 1]);
  }
}

function combineFloat64Levels(tree, n, operation) {
  for (let i = n - 1; i > 0; i--) {
    const a = tree[2 * i];
    const b = tree[2 * i + 1];
    if (operation === kSum) tree[i] = a + b;
    else if (operation === kMin) tree[i] = a < b ? a : b;
    else tree[i] = a > b ? a : b;
  }
}

// Copies n values into values and into tree[1..n], and returns the number of
// negative values.
function copyValues(array, n, values, tree) {
  let negatives = 0;
  for (let i = 0; i < n; i++) {
    const value = array[i];
    values[i] = value;
    tree[i + 1] = value;
    if (value < 0) negatives++;
  }
  return negatives;
}

// Adds each node into its parent, in increasing order, so that every node is
// complete before it is added.
function buildFenwick(tree, n) {
  for (let i = 1; i <= n; i++) {
    const parent = i + (i & -i);
    if (parent <= n) tree[parent] += tree[i];
  }
}

/**
 * A Fenwick tree, or binary indexed tree, of numbers. Updating a value and
 * computing the sum of a range of values both take O(log n) time.
 */
class FenwickTree {
  // tree[i] for 1 <= i <= size holds the sum of values[i - (i & -i), i).
  #tree;
  // The values themselves, so that get() is O(1) and exact.
  #values;
  #size = 0;
  // The number of negative values. While it is 0, the prefix sums never
  // decrease, and lowerBound() and upperBound() can use a binary search.
  #negatives = 0;

  /**
   * @param {number} size The number of values, which all start at 0.
   */
  constructor(size) {
    validateSize(size, 'size');
    this.#size = size;
    this.#tree = new Float64Array(size + 1);
    this.#values = new Float64Array(size);
  }

  /**
   * Creates a FenwickTree that holds the numbers of an iterable, in O(n)
   * time.
   * @param {Iterable<number>} iterable
   * @returns {FenwickTree}
   */
  static from(iterable) {
    const array = collectFinite(iterable);
    const fenwick = new FenwickTree(array.length);
    fenwick.#load(array);
    return fenwick;
  }

  #load(array) {
    const n = this.#size;
    const tree = this.#tree;
    this.#negatives = copyValues(array, n, this.#values, tree);
    buildFenwick(tree, n);
  }

  /** @type {number} */
  get size() {
    return this.#size;
  }

  #update(index, old, value) {
    const delta = value - old;
    if (delta - delta !== 0 || value - value !== 0) {
      throw new ERR_OUT_OF_RANGE('value', 'a finite number', value);
    }
    this.#values[index] = value;
    if ((old < 0) !== (value < 0)) this.#negatives += value < 0 ? 1 : -1;
    const tree = this.#tree;
    const n = this.#size;
    for (let i = index + 1; i <= n; i += i & -i) tree[i] += delta;
  }

  /**
   * Adds delta to the value at index.
   * @param {number} index
   * @param {number} delta
   */
  add(index, delta) {
    checkIndex(index, this.#size);
    validateFinite(delta, 'delta');
    const old = this.#values[index];
    this.#update(index, old, old + delta);
  }

  /**
   * Replaces the value at index.
   * @param {number} index
   * @param {number} value
   */
  set(index, value) {
    checkIndex(index, this.#size);
    validateFinite(value, 'value');
    this.#update(index, this.#values[index], value);
  }

  /**
   * @param {number} index
   * @returns {number} The value at index.
   */
  get(index) {
    checkIndex(index, this.#size);
    return this.#values[index];
  }

  /**
   * Returns the sum of the values at the indices from 0 up to, but not
   * including, end.
   * @param {number} end
   * @returns {number}
   */
  prefixSum(end) {
    const n = this.#size;
    if (!isUint32(end) || end > n) throwIndex('end', end, n);
    const tree = this.#tree;
    let sum = 0;
    for (let i = end; i > 0; i &= i - 1) sum += tree[i];
    return sum;
  }

  /**
   * Returns the sum of the values at the indices from start up to, but not
   * including, end.
   * @param {number} start
   * @param {number} end
   * @returns {number}
   */
  sum(start, end) {
    checkRange(start, end, this.#size);
    const tree = this.#tree;
    // prefixSum(end) - prefixSum(start), but the two walks stop where they
    // meet, as the rest of them is the same.
    let sum = 0;
    let i = end;
    let j = start;
    while (i > j) {
      sum += tree[i];
      i &= i - 1;
    }
    while (j > i) {
      sum -= tree[j];
      j &= j - 1;
    }
    return sum;
  }

  /**
   * Returns the smallest index for which prefixSum(index + 1) >= target, or
   * size when there is none. This takes O(log n) time while no value is
   * negative, and O(n) time otherwise.
   * @param {number} target
   * @returns {number}
   */
  lowerBound(target) {
    validateNotNaN(target, 'target');
    if (this.#negatives !== 0) return this.#scan(target, 0);
    const tree = this.#tree;
    const n = this.#size;
    // Find the largest position whose prefix sum is less than target.
    let position = 0;
    for (let step = highestPowerOfTwo(n); step > 0; step >>= 1) {
      const next = position + step;
      if (next <= n && tree[next] < target) {
        position = next;
        target -= tree[next];
      }
    }
    return position;
  }

  /**
   * Returns the smallest index for which prefixSum(index + 1) > target, or
   * size when there is none. This takes O(log n) time while no value is
   * negative, and O(n) time otherwise.
   * @param {number} target
   * @returns {number}
   */
  upperBound(target) {
    validateNotNaN(target, 'target');
    if (this.#negatives !== 0) return this.#scan(target, 1);
    const tree = this.#tree;
    const n = this.#size;
    let position = 0;
    for (let step = highestPowerOfTwo(n); step > 0; step >>= 1) {
      const next = position + step;
      if (next <= n && tree[next] <= target) {
        position = next;
        target -= tree[next];
      }
    }
    return position;
  }

  // A linear search, for when the prefix sums are not sorted.
  #scan(target, strict) {
    const values = this.#values;
    const n = this.#size;
    let sum = 0;
    for (let i = 0; i < n; i++) {
      sum += values[i];
      if (strict ? sum > target : sum >= target) return i;
    }
    return n;
  }

  /** @returns {number[]} The values. */
  toArray() {
    const values = this.#values;
    const array = [];
    for (let i = 0; i < this.#size; i++) ArrayPrototypePush(array, values[i]);
    return array;
  }

  /** @returns {Float64Array} A copy of the values. */
  toFloat64Array() {
    return TypedArrayPrototypeSlice(this.#values);
  }

  /**
   * Calls callback(value, index, tree) for each value.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    indexedForEach(this, fenwickTreeState, callback, thisArg);
  }

  /** @returns {Iterator<number>} The indices. */
  keys() {
    return new IndexedIterator(this, fenwickTreeState, kKeys);
  }

  /** @returns {Iterator<number>} The values. */
  values() {
    return new IndexedIterator(this, fenwickTreeState, kValues);
  }

  /** @returns {Iterator<[number, number]>} [index, value] pairs. */
  entries() {
    return new IndexedIterator(this, fenwickTreeState, kEntries);
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectStructure('FenwickTree', this.#size, this.toArray(),
                            depth, options, inspect);
  }

  static {
    // Not __proto__: null, which would put the object in dictionary mode,
    // where V8 cannot inline the accessors.
    fenwickTreeState = {
      size: (fenwick) => fenwick.#size,
      value: (fenwick, index) => fenwick.#values[index],
    };
  }
}

defineMethodAlias(FenwickTree, SymbolIterator, 'values');
setToStringTag(FenwickTree, 'FenwickTree');

// Both segment trees store the tree in one array of 2 * size slots. The
// values are the leaves, at size + index, and slot i, for 1 <= i < size, holds
// the combination of slots 2 * i and 2 * i + 1. When size is not a power of
// two, some slots combine values that are not next to each other, but the
// queries never read those slots, so the order of the values that reach
// combine() is always the order of their indices.

let segmentTreeState;

/**
 * A segment tree that combines values with any associative function, such
 * as a sum, a minimum or a greatest common divisor. Replacing a value and
 * combining the values in a range both take O(log n) time.
 */
class SegmentTree {
  #tree;
  #size = 0;
  #combine;
  #identity;

  /**
   * @param {{
   *   size: number,
   *   combine: (a: any, b: any) => any,
   *   identity: any,
   * }} options
   */
  constructor(options) {
    validateObject(options, 'options');
    const { size, combine, identity } = options;
    validateSize(size, 'options.size');
    validateFunction(combine, 'options.combine');
    this.#size = size;
    this.#combine = combine;
    this.#identity = identity;
    this.#tree = filledArray(2 * size, identity);
  }

  /**
   * Creates a SegmentTree that holds the values of an iterable, in O(n) time.
   * @param {Iterable<any>} iterable
   * @param {{ combine: Function, identity: any }} options
   * @returns {SegmentTree}
   */
  static from(iterable, options) {
    validateObject(options, 'options');
    const { combine, identity } = options;
    const array = collect(iterable);
    const n = array.length;
    const segment = new SegmentTree({ size: n, combine, identity });
    const tree = segment.#tree;
    copyLeaves(tree, array, n);
    combineLevels(tree, n, combine);
    return segment;
  }

  /** @type {number} */
  get size() {
    return this.#size;
  }

  /**
   * @param {number} index
   * @returns {any} The value at index.
   */
  get(index) {
    checkIndex(index, this.#size);
    return this.#tree[this.#size + index];
  }

  /**
   * Replaces the value at index.
   * @param {number} index
   * @param {any} value
   */
  set(index, value) {
    checkIndex(index, this.#size);
    const tree = this.#tree;
    const combine = this.#combine;
    let i = this.#size + index;
    tree[i] = value;
    for (i >>= 1; i > 0; i >>= 1) {
      tree[i] = combine(tree[2 * i], tree[2 * i + 1]);
    }
  }

  /**
   * Combines the values at the indices from start up to, but not including,
   * end, in order.
   * @param {number} start
   * @param {number} end
   * @returns {any} The combination, or the identity when start === end.
   */
  query(start, end) {
    const n = this.#size;
    checkRange(start, end, n);
    const identity = this.#identity;
    if (start === end) return identity;
    const tree = this.#tree;
    const combine = this.#combine;
    let left = identity;
    let right = identity;
    for (let l = start + n, r = end + n; l < r; l >>= 1, r >>= 1) {
      if (l & 1) left = combine(left, tree[l++]);
      if (r & 1) right = combine(tree[--r], right);
    }
    return combine(left, right);
  }

  /** @returns {any[]} The values. */
  toArray() {
    const n = this.#size;
    const tree = this.#tree;
    const array = [];
    for (let i = 0; i < n; i++) ArrayPrototypePush(array, tree[n + i]);
    return array;
  }

  /**
   * Calls callback(value, index, tree) for each value.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    indexedForEach(this, segmentTreeState, callback, thisArg);
  }

  /** @returns {Iterator<number>} The indices. */
  keys() {
    return new IndexedIterator(this, segmentTreeState, kKeys);
  }

  /** @returns {Iterator<any>} The values. */
  values() {
    return new IndexedIterator(this, segmentTreeState, kValues);
  }

  /** @returns {Iterator<[number, any]>} [index, value] pairs. */
  entries() {
    return new IndexedIterator(this, segmentTreeState, kEntries);
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectStructure('SegmentTree', this.#size, this.toArray(),
                            depth, options, inspect);
  }

  static {
    // Not __proto__: null, which would put the object in dictionary mode,
    // where V8 cannot inline the accessors.
    segmentTreeState = {
      size: (segment) => segment.#size,
      value: (segment, index) => segment.#tree[segment.#size + index],
    };
  }
}

defineMethodAlias(SegmentTree, SymbolIterator, 'values');
setToStringTag(SegmentTree, 'SegmentTree');

const kSum = 0;
const kMin = 1;
const kMax = 2;
const kOperations = ['sum', 'min', 'max'];
const kIdentities = [0, Infinity, -Infinity];

let float64SegmentTreeState;

/**
 * A segment tree of numbers, stored in a Float64Array, that computes sums,
 * minimums or maximums. The operation is built in, so it does not call a
 * function for each step.
 */
class Float64SegmentTree {
  #tree;
  #size = 0;
  #operation = 0;

  /**
   * @param {{ size: number, operation?: 'sum' | 'min' | 'max' }} options
   */
  constructor(options) {
    validateObject(options, 'options');
    const { size, operation = 'sum' } = options;
    validateSize(size, 'options.size');
    validateOneOf(operation, 'options.operation', kOperations);
    this.#size = size;
    this.#operation = operation === 'sum' ? kSum :
      operation === 'min' ? kMin : kMax;
    this.#tree = new Float64Array(2 * size);
    if (this.#operation !== kSum) {
      TypedArrayPrototypeFill(this.#tree, kIdentities[this.#operation]);
    }
  }

  /**
   * Creates a Float64SegmentTree that holds the numbers of an iterable, in
   * O(n) time.
   * @param {Iterable<number>} iterable
   * @param {{ operation?: 'sum' | 'min' | 'max' }} [options]
   * @returns {Float64SegmentTree}
   */
  static from(iterable, options = kEmptyObject) {
    validateObject(options, 'options');
    const array = collectNotNaN(iterable);
    const n = array.length;
    const segment = new Float64SegmentTree({
      size: n,
      operation: options.operation,
    });
    const tree = segment.#tree;
    copyLeaves(tree, array, n);
    combineFloat64Levels(tree, n, segment.#operation);
    return segment;
  }

  /** @type {number} */
  get size() {
    return this.#size;
  }

  /** @type {'sum' | 'min' | 'max'} */
  get operation() {
    return kOperations[this.#operation];
  }

  /**
   * @param {number} index
   * @returns {number} The value at index.
   */
  get(index) {
    checkIndex(index, this.#size);
    return this.#tree[this.#size + index];
  }

  /**
   * Replaces the value at index.
   * @param {number} index
   * @param {number} value
   */
  set(index, value) {
    checkIndex(index, this.#size);
    validateNotNaN(value, 'value');
    const tree = this.#tree;
    let i = this.#size + index;
    tree[i] = value;
    // For min and max, the slots above one that does not change do not change
    // either.
    switch (this.#operation) {
      case kSum:
        for (i >>= 1; i > 0; i >>= 1) tree[i] = tree[2 * i] + tree[2 * i + 1];
        break;
      case kMin:
        for (i >>= 1; i > 0; i >>= 1) {
          const a = tree[2 * i];
          const b = tree[2 * i + 1];
          const min = a < b ? a : b;
          if (tree[i] === min) return;
          tree[i] = min;
        }
        break;
      default:
        for (i >>= 1; i > 0; i >>= 1) {
          const a = tree[2 * i];
          const b = tree[2 * i + 1];
          const max = a > b ? a : b;
          if (tree[i] === max) return;
          tree[i] = max;
        }
    }
  }

  /**
   * Returns the sum, minimum or maximum of the values at the indices from
   * start up to, but not including, end.
   * @param {number} start
   * @param {number} end
   * @returns {number} The result, or 0, Infinity or -Infinity when
   *   start === end.
   */
  query(start, end) {
    const n = this.#size;
    checkRange(start, end, n);
    const tree = this.#tree;
    let l = start + n;
    let r = end + n;
    switch (this.#operation) {
      case kSum: {
        let sum = 0;
        for (; l < r; l >>= 1, r >>= 1) {
          if (l & 1) sum += tree[l++];
          if (r & 1) sum += tree[--r];
        }
        return sum;
      }
      case kMin: {
        let min = Infinity;
        for (; l < r; l >>= 1, r >>= 1) {
          if (l & 1) {
            const x = tree[l++];
            if (x < min) min = x;
          }
          if (r & 1) {
            const x = tree[--r];
            if (x < min) min = x;
          }
        }
        return min;
      }
      default: {
        let max = -Infinity;
        for (; l < r; l >>= 1, r >>= 1) {
          if (l & 1) {
            const x = tree[l++];
            if (x > max) max = x;
          }
          if (r & 1) {
            const x = tree[--r];
            if (x > max) max = x;
          }
        }
        return max;
      }
    }
  }

  /** @returns {number[]} The values. */
  toArray() {
    const n = this.#size;
    const tree = this.#tree;
    const array = [];
    for (let i = 0; i < n; i++) ArrayPrototypePush(array, tree[n + i]);
    return array;
  }

  /** @returns {Float64Array} A copy of the values. */
  toFloat64Array() {
    return TypedArrayPrototypeSlice(this.#tree, this.#size);
  }

  /**
   * Calls callback(value, index, tree) for each value.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    indexedForEach(this, float64SegmentTreeState, callback, thisArg);
  }

  /** @returns {Iterator<number>} The indices. */
  keys() {
    return new IndexedIterator(this, float64SegmentTreeState, kKeys);
  }

  /** @returns {Iterator<number>} The values. */
  values() {
    return new IndexedIterator(this, float64SegmentTreeState, kValues);
  }

  /** @returns {Iterator<[number, number]>} [index, value] pairs. */
  entries() {
    return new IndexedIterator(this, float64SegmentTreeState, kEntries);
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectStructure('Float64SegmentTree', this.#size, this.toArray(),
                            depth, options, inspect);
  }

  static {
    // Not __proto__: null, which would put the object in dictionary mode,
    // where V8 cannot inline the accessors.
    float64SegmentTreeState = {
      size: (segment) => segment.#size,
      value: (segment, index) => segment.#tree[segment.#size + index],
    };
  }
}

defineMethodAlias(Float64SegmentTree, SymbolIterator, 'values');
setToStringTag(Float64SegmentTree, 'Float64SegmentTree');

module.exports = {
  BigIntIntervalTree,
  BigIntRangeSet,
  FenwickTree,
  Float64SegmentTree,
  IntervalTree,
  RangeSet,
  SegmentTree,
};
