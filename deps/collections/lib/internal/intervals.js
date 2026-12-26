'use strict';

// The collections of ranges of node:collections/range: IntervalTree, which
// keeps every interval that is added to it, and RangeSet, which joins the
// ranges that touch.
//
// intervals_bigint.js is generated from this file by
// scripts/generate-bigint-intervals.js, and has to be generated again when this
// file changes. It is a copy because V8 optimizes a function for the types of
// the values it has seen. If the same code compared numbers and bigints, using
// a BigIntRangeSet anywhere in a program would make every RangeSet up to twice
// as slow. For the copy to work, everything here that depends on the type of
// the bounds has to come from interval_numbers.js, whose counterpart is
// interval_bigints.js.

const {
  Array,
  ArrayPrototypePush,
  ArrayPrototypeSplice,
  Float64Array,
  FunctionPrototypeCall,
  Int32Array,
  SymbolIterator,
  TypedArrayPrototypeSet,
  Uint8Array,
} = require('./primordials');

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_OUT_OF_RANGE,
  },
} = require('./errors');
const {
  validateFunction,
  validateObject,
  validateOneOf,
} = require('./validators');
const {
  customInspectSymbol,
  kEmptyObject,
} = require('./util');
const {
  defineMethodAlias,
  inspectStructure,
  kEntries,
  kKeys,
  kMaxPowerOfTwo,
  kValues,
  sameValueZero,
  setToStringTag,
  setupIteratorClass,
} = require('./collections');
const {
  growValues,
  isInteger,
  kEmptyValues,
  kHighest,
  kLowest,
  kOne,
  kZero,
  sortValues,
  toInteger,
  validateBound,
  validateMember,
  validateRange,
} = require('./interval_numbers');

// IntervalTree is an AVL tree ordered by (low, high, sequence number), where
// the sequence number is the order in which the intervals were added, so that
// every interval has a distinct key and equal intervals stay in the order they
// were added. Each node also holds the largest high in its subtree, which lets
// queries skip the subtrees that cannot overlap. The nodes are integer handles
// into parallel typed arrays, and freed nodes are kept in a free list that is
// linked through the left array.

const kNone = -1;
// Typed arrays of up to 64 bytes are allocated on the JavaScript heap; larger
// ones need a separate backing store, which takes about 50 times as long to
// allocate. So the store starts with 8 nodes.
const kInitialCapacity = 8;
// An AVL tree of 2 ** 30 nodes is at most 44 levels high. The scratch stacks
// hold one path from the root.
const kMaxDepth = 64;

const kEmptyFloat64Array = new Float64Array(0);
const kEmptyInt32Array = new Int32Array(0);
const kEmptyUint8Array = new Uint8Array(0);

function allocateSmiArray(n) {
  const array = new Array(n);
  for (let i = 0; i < n; i++) array[i] = 0;
  return array;
}

// Scratch space for one path from the root, and for the stack of a walk. No
// user code runs while they are in use, so all the trees can share them. They
// are arrays of small integers rather than Int32Arrays, which at this length
// would need a separate backing store.
const sharedPath = allocateSmiArray(kMaxDepth);
const sharedStack = allocateSmiArray(kMaxDepth);

// Returns the order of n intervals by (low, high, index), or undefined when
// they are already in that order.
function sortIntervals(lows, highs, n) {
  let i = 1;
  while (i < n && (lows[i - 1] < lows[i] ||
                   (lows[i - 1] === lows[i] && highs[i - 1] <= highs[i]))) {
    i++;
  }
  if (i >= n) return undefined;
  const order = sortValues(lows, n);
  // Sort each run of intervals with the same low by high.
  for (let start = 0; start < n;) {
    const low = lows[order[start]];
    let end = start + 1;
    while (end < n && lows[order[end]] === low) end++;
    const length = end - start;
    if (length > 1) {
      const runHighs = [];
      for (let k = start; k < end; k++) {
        ArrayPrototypePush(runHighs, highs[order[k]]);
      }
      const runOrder = sortValues(runHighs, length);
      for (let k = 0; k < length; k++) runOrder[k] = order[start + runOrder[k]];
      TypedArrayPrototypeSet(order, runOrder, start);
    }
    start = end;
  }
  return order;
}

class IntervalStore {
  constructor() {
    // A store with no capacity shares empty arrays, which are never written:
    // grow() replaces them before the first node is added.
    this.capacity = 0;
    this.low = kEmptyValues;
    this.high = kEmptyValues;
    this.max = kEmptyValues;
    this.seq = kEmptyFloat64Array;
    this.left = kEmptyInt32Array;
    this.right = kEmptyInt32Array;
    this.height = kEmptyUint8Array;
    this.values = [];
    this.root = kNone;
    this.size = 0;
    this.used = 0;
    this.free = kNone;
    this.nextSeq = 0;
    // Incremented by every change, so that iterators know when to find their
    // place again.
    this.version = 0;
  }

  grow(capacity) {
    if (capacity > kMaxPowerOfTwo) {
      throw new ERR_OUT_OF_RANGE('size', `<= ${kMaxPowerOfTwo}`, capacity);
    }
    const grow = (Type, array) => {
      const grown = new Type(capacity);
      TypedArrayPrototypeSet(grown, array);
      return grown;
    };
    this.low = growValues(this.low, capacity);
    this.high = growValues(this.high, capacity);
    this.max = growValues(this.max, capacity);
    this.seq = grow(Float64Array, this.seq);
    this.left = grow(Int32Array, this.left);
    this.right = grow(Int32Array, this.right);
    this.height = grow(Uint8Array, this.height);
    const values = this.values;
    for (let i = this.capacity; i < capacity; i++) {
      ArrayPrototypePush(values, undefined);
    }
    this.capacity = capacity;
  }

  // Adds the intervals to the store, which must be empty, as inserting them in
  // turn would, but into a tree that is as low as possible.
  load(lows, highs, values) {
    const n = values.length;
    let capacity = kInitialCapacity;
    while (capacity < n) capacity *= 2;
    this.grow(capacity);
    const order = sortIntervals(lows, highs, n);
    for (let node = 0; node < n; node++) {
      const index = order === undefined ? node : order[node];
      this.low[node] = lows[index];
      this.high[node] = highs[index];
      this.seq[node] = index;
      this.values[node] = values[index];
    }
    this.root = this.build(0, n);
    this.size = n;
    this.used = n;
    this.nextSeq = n;
    this.version++;
  }

  // Links the nodes from start to end - 1, which are in order, into a tree and
  // returns its root.
  build(start, end) {
    if (start === end) return kNone;
    const node = (start + end) >>> 1;
    this.left[node] = this.build(start, node);
    this.right[node] = this.build(node + 1, end);
    this.update(node);
    return node;
  }

  allocate() {
    let node = this.free;
    if (node !== kNone) {
      this.free = this.left[node];
      return node;
    }
    if (this.used === this.capacity) {
      this.grow(this.capacity === 0 ? kInitialCapacity : this.capacity * 2);
    }
    node = this.used++;
    return node;
  }

  update(node) {
    const left = this.left[node];
    const right = this.right[node];
    const height = this.height;
    const max = this.max;
    const hl = left === kNone ? 0 : height[left];
    const hr = right === kNone ? 0 : height[right];
    height[node] = (hl > hr ? hl : hr) + 1;
    let m = this.high[node];
    if (left !== kNone && max[left] > m) m = max[left];
    if (right !== kNone && max[right] > m) m = max[right];
    max[node] = m;
  }

  heightOf(node) {
    return node === kNone ? 0 : this.height[node];
  }

  rotateLeft(node) {
    const right = this.right[node];
    this.right[node] = this.left[right];
    this.left[right] = node;
    this.update(node);
    this.update(right);
    return right;
  }

  rotateRight(node) {
    const left = this.left[node];
    this.left[node] = this.right[left];
    this.right[left] = node;
    this.update(node);
    this.update(left);
    return left;
  }

  // Restores the balance of node, whose subtrees are balanced, and returns
  // the root of the subtree.
  rebalance(node) {
    const left = this.left[node];
    const right = this.right[node];
    const hl = this.heightOf(left);
    const hr = this.heightOf(right);
    if (hl > hr + 1) {
      if (this.heightOf(this.left[left]) < this.heightOf(this.right[left])) {
        this.left[node] = this.rotateLeft(left);
      }
      return this.rotateRight(node);
    }
    if (hr > hl + 1) {
      if (this.heightOf(this.right[right]) < this.heightOf(this.left[right])) {
        this.right[node] = this.rotateRight(right);
      }
      return this.rotateLeft(node);
    }
    this.update(node);
    return node;
  }

  // Rebalances the nodes path[depth - 1] up to path[0], the root. Stops early
  // at a subtree whose height and max did not change, as nothing changes above
  // it, but not before path[changed], a node whose own interval was replaced.
  fixPath(depth, changed) {
    const path = sharedPath;
    for (let k = depth - 1; k >= 0; k--) {
      const node = path[k];
      const height = this.height[node];
      const max = this.max[node];
      const root = this.rebalance(node);
      if (root !== node) {
        if (k === 0) {
          this.root = root;
        } else {
          const parent = path[k - 1];
          if (this.left[parent] === node) this.left[parent] = root;
          else this.right[parent] = root;
        }
      }
      if (k <= changed && this.height[root] === height &&
          this.max[root] === max) {
        return;
      }
    }
  }

  insert(lo, hi, value) {
    const node = this.allocate();
    const low = this.low;
    const high = this.high;
    const left = this.left;
    const right = this.right;
    const path = sharedPath;
    low[node] = lo;
    high[node] = hi;
    this.max[node] = hi;
    this.seq[node] = this.nextSeq++;
    left[node] = kNone;
    right[node] = kNone;
    this.height[node] = 1;
    this.values[node] = value;
    let depth = 0;
    let parent = kNone;
    let goLeft = false;
    let current = this.root;
    // The new node has the largest sequence number, so it goes after the
    // intervals that are equal to it.
    while (current !== kNone) {
      path[depth++] = parent = current;
      const l = low[current];
      goLeft = lo < l || (lo === l && hi < high[current]);
      current = goLeft ? left[current] : right[current];
    }
    if (parent === kNone) {
      this.root = node;
    } else if (goLeft) {
      left[parent] = node;
    } else {
      right[parent] = node;
    }
    this.fixPath(depth, depth);
    this.size++;
    this.version++;
  }

  // Returns the first node that holds [lo, hi] and a value that is the same as
  // value, or kNone.
  find(lo, hi, value) {
    const low = this.low;
    const high = this.high;
    const left = this.left;
    const right = this.right;
    const stack = sharedStack;
    let top = 0;
    // Stack the nodes whose key is at least (lo, hi), as an in-order walk
    // that starts at the first of them.
    let node = this.root;
    while (node !== kNone) {
      const l = low[node];
      if (l > lo || (l === lo && high[node] >= hi)) {
        stack[top++] = node;
        node = left[node];
      } else {
        node = right[node];
      }
    }
    while (top > 0) {
      node = stack[--top];
      if (low[node] !== lo || high[node] !== hi) return kNone;
      if (sameValueZero(this.values[node], value)) return node;
      for (let child = right[node]; child !== kNone; child = left[child]) {
        stack[top++] = child;
      }
    }
    return kNone;
  }

  // Removes node, which must be in the tree.
  remove(node) {
    const low = this.low;
    const high = this.high;
    const seq = this.seq;
    const left = this.left;
    const right = this.right;
    const path = sharedPath;
    const lo = low[node];
    const hi = high[node];
    const sq = seq[node];
    // Find the path to node.
    let depth = 0;
    let current = this.root;
    for (;;) {
      path[depth++] = current;
      if (current === node) break;
      const l = low[current];
      const h = high[current];
      const goLeft = lo < l || (lo === l && (hi < h ||
                                             (hi === h && sq < seq[current])));
      current = goLeft ? left[current] : right[current];
    }
    const changed = depth - 1;
    let target = node;
    if (left[node] !== kNone && right[node] !== kNone) {
      // Move the next interval into node, and remove its node instead.
      target = right[node];
      path[depth++] = target;
      while (left[target] !== kNone) {
        target = left[target];
        path[depth++] = target;
      }
      low[node] = low[target];
      high[node] = high[target];
      seq[node] = seq[target];
      this.values[node] = this.values[target];
    }
    const child = left[target] !== kNone ? left[target] : right[target];
    depth--;
    if (depth === 0) {
      this.root = child;
    } else {
      const parent = path[depth - 1];
      if (left[parent] === target) left[parent] = child;
      else right[parent] = child;
    }
    this.values[target] = undefined;
    left[target] = this.free;
    this.free = target;
    this.fixPath(depth, changed);
    this.size--;
    this.version++;
  }

  clear() {
    const values = this.values;
    for (let i = 0; i < this.used; i++) values[i] = undefined;
    this.root = kNone;
    this.size = 0;
    this.used = 0;
    this.free = kNone;
    this.version++;
  }
}

// Iterates over the intervals that match a query, in order. Each step of an
// in-order walk is amortized O(1). The walk is kept on a stack of nodes, which
// is only valid while the tree is not changed, so the iterator remembers the
// key of the last interval it returned, and when the tree has changed it
// finds the next interval after that key in O(log n) time. This makes
// iterators live: an interval that is added and sorts after the last interval
// returned is visited, and one that is removed before it is reached is not.
//
// An interval matches when low < lowLimit (or <= when lowInclusive) and
// high > highLimit (or >= when highInclusive), and, when nonEmpty is set,
// low < high.
let advanceIterator;

class IntervalTreeIterator {
  #store;
  #kind = 0;
  #lowLimit = kZero;
  #lowInclusive;
  #highLimit = kZero;
  #highInclusive;
  #nonEmpty;
  #stack = [];
  #top = 0;
  // -1 forces the first call to next() to find the start.
  #version = -1;
  #lastLow = kLowest;
  #lastHigh = kLowest;
  #lastSeq = -1;

  constructor(store, kind, lowLimit, lowInclusive, highLimit,
              highInclusive, nonEmpty) {
    this.#store = store;
    this.#kind = kind;
    this.#lowLimit = lowLimit;
    this.#highLimit = highLimit;
    this.#lowInclusive = lowInclusive;
    this.#highInclusive = highInclusive;
    this.#nonEmpty = nonEmpty;
  }

  #lowMatches(low) {
    return this.#lowInclusive ? low <= this.#lowLimit : low < this.#lowLimit;
  }

  #highMatches(high) {
    return this.#highInclusive ?
      high >= this.#highLimit : high > this.#highLimit;
  }

  // Stacks node and the nodes on its left spine, skipping the subtrees that
  // have no match and the nodes whose low is too large.
  #pushLeft(store, node) {
    const max = store.max;
    const low = store.low;
    const left = store.left;
    const stack = this.#stack;
    while (node !== kNone && this.#highMatches(max[node])) {
      if (this.#lowMatches(low[node])) stack[this.#top++] = node;
      node = left[node];
    }
  }

  // Rebuilds the stack so that its top is the first candidate after the last
  // interval returned.
  #seek(store) {
    const low = store.low;
    const high = store.high;
    const seq = store.seq;
    const max = store.max;
    const left = store.left;
    const right = store.right;
    const stack = this.#stack;
    const lastLow = this.#lastLow;
    const lastHigh = this.#lastHigh;
    const lastSeq = this.#lastSeq;
    this.#top = 0;
    let node = store.root;
    while (node !== kNone && this.#highMatches(max[node])) {
      const l = low[node];
      const h = high[node];
      if (l > lastLow || (l === lastLow && (h > lastHigh ||
                                            (h === lastHigh &&
                                             seq[node] > lastSeq)))) {
        if (this.#lowMatches(l)) stack[this.#top++] = node;
        node = left[node];
      } else {
        node = right[node];
      }
    }
  }

  // Returns the next matching node, or kNone when the iterator is done.
  #advance() {
    const store = this.#store;
    if (store === undefined) return kNone;
    if (this.#version !== store.version) {
      this.#seek(store);
      this.#version = store.version;
    }
    const stack = this.#stack;
    const low = store.low;
    const high = store.high;
    while (this.#top > 0) {
      const node = stack[--this.#top];
      this.#pushLeft(store, store.right[node]);
      const l = low[node];
      const h = high[node];
      if (this.#highMatches(h) && (!this.#nonEmpty || l < h)) {
        this.#lastLow = l;
        this.#lastHigh = h;
        this.#lastSeq = store.seq[node];
        return node;
      }
    }
    this.#store = undefined;
    this.#stack = undefined;
    return kNone;
  }

  next() {
    const store = this.#store;
    const node = this.#advance();
    if (node === kNone) return { value: undefined, done: true };
    let value;
    if (this.#kind === kValues) {
      value = store.values[node];
    } else if (this.#kind === kEntries) {
      value = [store.low[node], store.high[node], store.values[node]];
    } else {
      value = [store.low[node], store.high[node]];
    }
    return { value, done: false };
  }

  static {
    advanceIterator = (iterator) => iterator.#advance();
  }
}

setupIteratorClass(IntervalTreeIterator, 'IntervalTree Iterator');

function validateInterval(low, high) {
  validateBound(low, 'low');
  validateBound(high, 'high');
  if (low > high) throw new ERR_OUT_OF_RANGE('low', `<= ${high}`, low);
}

// Validates the [low, high, value] entries of an iterable. Kept apart from the
// code that follows it, like collectFinite().
function collectIntervals(iterable) {
  const lows = [];
  const highs = [];
  const values = [];
  let n = 0;
  for (const entry of iterable) {
    if (entry === null || typeof entry !== 'object') {
      throw new ERR_INVALID_ARG_TYPE('entry', 'Array', entry);
    }
    const low = entry[0];
    const high = entry[1];
    validateInterval(low, high);
    lows[n] = low;
    highs[n] = high;
    values[n++] = entry[2];
  }
  return { lows, highs, values };
}

/**
 * A set of intervals of numbers, each with a value, that finds the intervals
 * that overlap an interval or contain a point in O(log n + k) time for k
 * results. The same interval can be added more than once.
 */
class IntervalTree {
  #store = new IntervalStore();
  #halfOpen;

  /**
   * @param {{ bounds?: 'closed' | 'half-open' }} [options]
   */
  constructor(options = kEmptyObject) {
    validateObject(options, 'options');
    const { bounds = 'closed' } = options;
    validateOneOf(bounds, 'options.bounds', ['closed', 'half-open']);
    this.#halfOpen = bounds === 'half-open';
  }

  /**
   * Creates an IntervalTree that holds the [low, high, value] entries of an
   * iterable.
   * @param {Iterable<[number, number, any]>} iterable
   * @param {{ bounds?: 'closed' | 'half-open' }} [options]
   * @returns {IntervalTree}
   */
  static from(iterable, options) {
    const tree = new IntervalTree(options);
    const { lows, highs, values } = collectIntervals(iterable);
    if (values.length > 0) tree.#store.load(lows, highs, values);
    return tree;
  }

  /** @type {number} */
  get size() {
    return this.#store.size;
  }

  /** @type {'closed' | 'half-open'} */
  get bounds() {
    return this.#halfOpen ? 'half-open' : 'closed';
  }

  /**
   * Adds the interval from low to high, with a value. An interval that is
   * already in the tree is added again.
   * @param {number} low
   * @param {number} high
   * @param {any} [value]
   * @returns {IntervalTree} The tree.
   */
  add(low, high, value) {
    validateInterval(low, high);
    this.#store.insert(low, high, value);
    return this;
  }

  /**
   * Returns whether the tree holds the interval from low to high with a value
   * that is the same as value, as by the SameValueZero algorithm.
   * @param {number} low
   * @param {number} high
   * @param {any} [value]
   * @returns {boolean}
   */
  has(low, high, value) {
    validateInterval(low, high);
    return this.#store.find(low, high, value) !== kNone;
  }

  /**
   * Removes the first interval from low to high with a value that is the same
   * as value, as by the SameValueZero algorithm.
   * @param {number} low
   * @param {number} high
   * @param {any} [value]
   * @returns {boolean} Whether an interval was removed.
   */
  delete(low, high, value) {
    validateInterval(low, high);
    const store = this.#store;
    const node = store.find(low, high, value);
    if (node === kNone) return false;
    store.remove(node);
    return true;
  }

  /** Removes all intervals. */
  clear() {
    this.#store.clear();
  }

  /**
   * Returns the intervals that overlap the interval from low to high, in
   * order.
   * @param {number} low
   * @param {number} high
   * @returns {Iterator<[number, number, any]>} [low, high, value] entries.
   */
  overlapping(low, high) {
    validateInterval(low, high);
    if (this.#halfOpen) {
      // [a, b) and [low, high) overlap when a < high and b > low, and
      // neither is empty. An empty query matches nothing: an iterator without
      // a store is done.
      const store = low === high ? undefined : this.#store;
      return new IntervalTreeIterator(store, kEntries,
                                      high, false, low, false, true);
    }
    return new IntervalTreeIterator(this.#store, kEntries,
                                    high, true, low, true, false);
  }

  /**
   * Returns the intervals that contain a point, in order.
   * @param {number} point
   * @returns {Iterator<[number, number, any]>} [low, high, value] entries.
   */
  containing(point) {
    validateBound(point, 'point');
    return new IntervalTreeIterator(this.#store, kEntries,
                                    point, true, point, !this.#halfOpen,
                                    false);
  }

  #all(kind) {
    return new IntervalTreeIterator(this.#store, kind,
                                    kHighest, true, kLowest, true, false);
  }

  /**
   * @returns {Array<[number, number, any]>} The [low, high, value] entries,
   *   in order.
   */
  toArray() {
    const store = this.#store;
    const iterator = this.#all(kEntries);
    const array = [];
    for (let node = advanceIterator(iterator); node !== kNone;
      node = advanceIterator(iterator)) {
      ArrayPrototypePush(array,
                         [store.low[node], store.high[node], store.values[node]]);
    }
    return array;
  }

  /**
   * Calls callback(value, low, high, tree) for each interval, in order.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    const store = this.#store;
    const iterator = this.#all(kEntries);
    for (let node = advanceIterator(iterator); node !== kNone;
      node = advanceIterator(iterator)) {
      FunctionPrototypeCall(callback, thisArg, store.values[node],
                            store.low[node], store.high[node], this);
    }
  }

  /** @returns {Iterator<[number, number]>} The [low, high] intervals. */
  keys() {
    return this.#all(kKeys);
  }

  /** @returns {Iterator<any>} The values. */
  values() {
    return this.#all(kValues);
  }

  /** @returns {Iterator<[number, number, any]>} [low, high, value] entries. */
  entries() {
    return this.#all(kEntries);
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectStructure('IntervalTree', this.#store.size, this.toArray(),
                            depth, options, inspect);
  }
}

defineMethodAlias(IntervalTree, SymbolIterator, 'entries');
setToStringTag(IntervalTree, 'IntervalTree');

// RangeSet keeps its ranges in order, as parallel arrays of starts and ends,
// split into chunks. No two ranges overlap or touch, so the ends are in order
// too. Finding a range takes two binary searches, first for its chunk and then
// in it, and adding or removing one moves at most the other ranges in its
// chunk. This is a B+ tree of two levels: the array of chunks is short enough
// that moving its items is cheap, up to millions of ranges.

// The maximum number of ranges in a chunk.
const kMaxChunk = 128;
const kInitialChunk = 4;

// The set operations, as the four results for an integer that is in neither
// set (bit 0), only in the first (bit 1), only in the second (bit 2), and in
// both (bit 3).
const kUnion = 0b1110;
const kIntersection = 0b1000;
const kDifference = 0b0010;
const kReverseDifference = 0b0100;
const kSymmetricDifference = 0b0110;

class RangeChunk {
  constructor(capacity) {
    this.starts = growValues(kEmptyValues, capacity);
    this.ends = growValues(kEmptyValues, capacity);
    this.length = 0;
  }
}

class RangeStore {
  constructor() {
    // No chunk is empty.
    this.chunks = [];
    this.size = 0;
    // The result of locate().
    this.chunk = 0;
    this.index = -1;
    // Incremented by every change, so that iterators know when to find their
    // place again.
    this.version = 0;
  }

  // Finds the last range that starts at or before value. Sets chunk and index
  // to its position and returns true, or sets them to 0 and -1, the position
  // before the first range, and returns false when there is none.
  locate(value) {
    const chunks = this.chunks;
    let low = 0;
    let high = chunks.length;
    while (low < high) {
      const middle = (low + high) >>> 1;
      if (chunks[middle].starts[0] <= value) low = middle + 1;
      else high = middle;
    }
    if (low === 0) {
      this.chunk = 0;
      this.index = -1;
      return false;
    }
    this.chunk = low - 1;
    const { starts, length } = chunks[low - 1];
    low = 1;
    high = length;
    while (low < high) {
      const middle = (low + high) >>> 1;
      if (starts[middle] <= value) low = middle + 1;
      else high = middle;
    }
    this.index = low - 1;
    return true;
  }

  // Returns whether a range contains value. If so, locate() has found it.
  contains(value) {
    return this.locate(value) &&
      value < this.chunks[this.chunk].ends[this.index];
  }

  // Adds a range that is not empty.
  add(start, end) {
    let index = 0;
    if (this.locate(start)) {
      const { starts, ends } = this.chunks[this.chunk];
      index = this.index;
      const last = ends[index];
      if (end <= last) return;
      if (start <= last) start = starts[index];
      else index++;
    }
    // Count the ranges, from that position, that the new one joins.
    const chunks = this.chunks;
    let c = this.chunk;
    let i = index;
    if (c < chunks.length && i === chunks[c].length) {
      c++;
      i = 0;
    }
    const firstChunk = c;
    const firstIndex = i;
    let count = 0;
    while (c < chunks.length) {
      const { starts, ends, length } = chunks[c];
      if (starts[i] > end) break;
      if (ends[i] > end) end = ends[i];
      count++;
      if (++i === length) {
        c++;
        i = 0;
      }
    }
    if (count === 0) {
      this.insert(this.chunk, index, start, end);
    } else {
      // The first of them becomes the new range.
      const { starts, ends } = chunks[firstChunk];
      starts[firstIndex] = start;
      ends[firstIndex] = end;
      if (count > 1) this.remove(firstChunk, firstIndex + 1, count - 1);
    }
    this.version++;
  }

  // Removes the integers of a range that is not empty.
  delete(start, end) {
    let index = 0;
    if (this.locate(start)) {
      const { starts, ends } = this.chunks[this.chunk];
      index = this.index;
      const last = ends[index];
      if (last <= start) {
        index++;
      } else if (starts[index] < start) {
        ends[index++] = start;
        this.version++;
        if (last > end) {
          this.insert(this.chunk, index, end, last);
          return;
        }
      }
    }
    const chunks = this.chunks;
    let c = this.chunk;
    let i = index;
    if (c < chunks.length && i === chunks[c].length) {
      c++;
      i = 0;
    }
    const firstChunk = c;
    const firstIndex = i;
    let count = 0;
    while (c < chunks.length) {
      const { starts, ends, length } = chunks[c];
      if (starts[i] >= end) break;
      if (ends[i] > end) {
        starts[i] = end;
        this.version++;
        break;
      }
      count++;
      if (++i === length) {
        c++;
        i = 0;
      }
    }
    if (count > 0) {
      this.remove(firstChunk, firstIndex, count);
      this.version++;
    }
  }

  // Adds a range after all the others, which it must not touch.
  append(start, end) {
    const last = this.chunks.length - 1;
    this.insert(last === -1 ? 0 : last,
                last === -1 ? 0 : this.chunks[last].length, start, end);
  }

  // Puts a range at a position, which can be at the end of a chunk.
  insert(c, index, start, end) {
    const chunks = this.chunks;
    if (chunks.length === 0) {
      ArrayPrototypePush(chunks, new RangeChunk(kInitialChunk));
    }
    let chunk = chunks[c];
    if (chunk.length === kMaxChunk) {
      const added = new RangeChunk(kMaxChunk);
      if (c === chunks.length - 1 && index === kMaxChunk) {
        // Adding ranges in ascending order leaves full chunks behind.
        ArrayPrototypePush(chunks, added);
        chunk = added;
        index = 0;
      } else {
        const half = kMaxChunk / 2;
        for (let i = half; i < kMaxChunk; i++) {
          added.starts[i - half] = chunk.starts[i];
          added.ends[i - half] = chunk.ends[i];
        }
        added.length = kMaxChunk - half;
        chunk.length = half;
        ArrayPrototypeSplice(chunks, c + 1, 0, added);
        if (index > half) {
          chunk = added;
          index -= half;
        }
      }
    } else if (chunk.length === chunk.starts.length) {
      chunk.starts = growValues(chunk.starts, chunk.length * 2);
      chunk.ends = growValues(chunk.ends, chunk.length * 2);
    }
    const { starts, ends } = chunk;
    for (let i = chunk.length; i > index; i--) {
      starts[i] = starts[i - 1];
      ends[i] = ends[i - 1];
    }
    starts[index] = start;
    ends[index] = end;
    chunk.length++;
    this.size++;
  }

  // Removes count ranges from a position, which can be at the end of a chunk.
  remove(c, index, count) {
    const chunks = this.chunks;
    this.size -= count;
    if (index === chunks[c].length) {
      c++;
      index = 0;
    }
    const first = c;
    let emptyFrom = c;
    let emptyCount = 0;
    while (count > 0) {
      const chunk = chunks[c];
      const { starts, ends, length } = chunk;
      if (index === 0 && count >= length) {
        if (emptyCount++ === 0) emptyFrom = c;
        count -= length;
      } else {
        const n = count < length - index ? count : length - index;
        for (let i = index + n; i < length; i++) {
          starts[i - n] = starts[i];
          ends[i - n] = ends[i];
        }
        chunk.length = length - n;
        count -= n;
      }
      c++;
      index = 0;
    }
    if (emptyCount > 0) ArrayPrototypeSplice(chunks, emptyFrom, emptyCount);
    // At most two chunks got shorter, or became neighbors: first and the one
    // after it.
    this.join(first + 1);
    this.join(first);
    if (first > 0) this.join(first - 1);
  }

  // Joins a chunk with the next one when they are at most half full together,
  // so that chunks are at least a quarter full on average.
  join(c) {
    const chunks = this.chunks;
    if (c + 1 >= chunks.length) return;
    const chunk = chunks[c];
    const next = chunks[c + 1];
    const offset = chunk.length;
    const length = offset + next.length;
    if (length > kMaxChunk / 2) return;
    if (length > chunk.starts.length) {
      chunk.starts = growValues(chunk.starts, kMaxChunk);
      chunk.ends = growValues(chunk.ends, kMaxChunk);
    }
    for (let i = offset; i < length; i++) {
      chunk.starts[i] = next.starts[i - offset];
      chunk.ends[i] = next.ends[i - offset];
    }
    chunk.length = length;
    ArrayPrototypeSplice(chunks, c + 1, 1);
  }

  clear() {
    this.chunks = [];
    this.size = 0;
    this.version++;
  }
}

// Goes through the starts and ends of the ranges of a store, in order.
class BoundaryCursor {
  constructor(store) {
    this.chunks = store.chunks;
    this.chunk = 0;
    this.index = 0;
    // Whether the boundaries passed so far leave a range open: 0 or 1.
    this.inside = 0;
    this.done = store.size === 0;
    this.value = this.done ? kZero : this.chunks[0].starts[0];
  }

  advance() {
    let chunk = this.chunks[this.chunk];
    if (this.inside === 0) {
      this.inside = 1;
      this.value = chunk.ends[this.index];
      return;
    }
    this.inside = 0;
    if (++this.index === chunk.length) {
      this.index = 0;
      if (++this.chunk === this.chunks.length) {
        this.done = true;
        return;
      }
      chunk = this.chunks[this.chunk];
    }
    this.value = chunk.starts[this.index];
  }
}

// Appends the result of a set operation on two stores to target. Without a
// target, returns whether the result is empty.
function combine(first, second, operation, target) {
  const a = new BoundaryCursor(first);
  const b = new BoundaryCursor(second);
  let inside = 0;
  let start = kZero;
  while (!a.done || !b.done) {
    // The next boundary of either. A boundary of both is passed in one step, so
    // the ranges of the result can't touch.
    const value = b.done || (!a.done && a.value <= b.value) ? a.value : b.value;
    if (!a.done && a.value === value) a.advance();
    if (!b.done && b.value === value) b.advance();
    const now = (operation >> (a.inside + 2 * b.inside)) & 1;
    if (now !== inside) {
      if (target === undefined) return false;
      if (now === 1) start = value;
      else target.append(start, value);
      inside = now;
    }
  }
  return true;
}

// The kinds of RangeSetIterator.
const kRanges = 0;
const kGaps = 1;

// Iterates over the ranges of a set, or the gaps between them, from one integer
// up to another. Its state is the integer after the last one returned, from
// which it can find its place again when the set has changed. This makes
// iterators live, without ever returning an integer twice: when the last range
// returned has become longer, the added part is returned as a range.
let forEachRange;

class RangeSetIterator {
  #store;
  #kind;
  // Whether the iterator started from, or ends at, an integer.
  #started;
  #limited;
  #position = kZero;
  #limit = kZero;
  // The first range that ends after #position, while the version is the same.
  #version = -1;
  #chunk = 0;
  #index = 0;
  // The last range or gap returned.
  #start = kZero;
  #end = kZero;

  constructor(store, kind, start, end) {
    this.#store = store;
    this.#kind = kind;
    this.#started = start !== undefined;
    this.#limited = end !== undefined;
    if (this.#started) this.#position = start;
    if (this.#limited) this.#limit = end;
  }

  #seek(store) {
    this.#version = store.version;
    if (!this.#started || !store.locate(this.#position)) {
      this.#chunk = 0;
      this.#index = 0;
      return;
    }
    this.#chunk = store.chunk;
    this.#index = store.index;
    const chunk = store.chunks[store.chunk];
    if (chunk.ends[store.index] <= this.#position) this.#skip(chunk);
  }

  // Goes to the next range.
  #skip(chunk) {
    if (++this.#index === chunk.length) {
      this.#index = 0;
      this.#chunk++;
    }
  }

  // Sets #start and #end to the next range or gap and returns true, or returns
  // false when the iterator is done.
  #advance() {
    const store = this.#store;
    if (store === undefined) return false;
    if (this.#version !== store.version) this.#seek(store);
    const chunks = store.chunks;
    while (!this.#limited || this.#position < this.#limit) {
      const chunk = this.#chunk < chunks.length ?
        chunks[this.#chunk] : undefined;
      if (this.#kind === kRanges) {
        if (chunk === undefined) break;
        let start = chunk.starts[this.#index];
        let end = chunk.ends[this.#index];
        if (this.#limited && start >= this.#limit) break;
        if (this.#started && start < this.#position) start = this.#position;
        if (this.#limited && end > this.#limit) end = this.#limit;
        else this.#skip(chunk);
        this.#started = true;
        this.#position = end;
        this.#start = start;
        this.#end = end;
        return true;
      }
      // Gaps always have a limit.
      let end = this.#limit;
      if (chunk !== undefined) {
        const next = chunk.starts[this.#index];
        if (next <= this.#position) {
          this.#position = chunk.ends[this.#index];
          this.#skip(chunk);
          continue;
        }
        if (next < end) end = next;
      }
      this.#start = this.#position;
      this.#end = end;
      this.#position = end;
      return true;
    }
    this.#store = undefined;
    return false;
  }

  next() {
    if (!this.#advance()) return { value: undefined, done: true };
    return { value: [this.#start, this.#end], done: false };
  }

  static {
    forEachRange = (iterator, callback, thisArg, set) => {
      while (iterator.#advance()) {
        FunctionPrototypeCall(callback, thisArg, iterator.#start, iterator.#end,
                              set);
      }
    };
  }
}

setupIteratorClass(RangeSetIterator, 'RangeSet Iterator');

/**
 * A set of integers that is stored as ranges. A range has a start, which is
 * included, and an end, which is not. Ranges that overlap or touch are joined.
 */
class RangeSet {
  #store = new RangeStore();

  /**
   * Creates a RangeSet that holds the integers of the [start, end] ranges of an
   * iterable.
   * @param {Iterable<[number, number]>} iterable
   * @returns {RangeSet}
   */
  static from(iterable) {
    const set = new RangeSet();
    for (const range of iterable) {
      if (range === null || typeof range !== 'object') {
        throw new ERR_INVALID_ARG_TYPE('range', 'Array', range);
      }
      set.addRange(range[0], range[1]);
    }
    return set;
  }

  /**
   * The number of ranges.
   * @type {number}
   */
  get size() {
    return this.#store.size;
  }

  /**
   * Adds an integer.
   * @param {number} value
   * @returns {RangeSet} The set.
   */
  add(value) {
    validateMember(value);
    value = toInteger(value);
    this.#store.add(value, value + kOne);
    return this;
  }

  /**
   * Adds the integers from start up to, but not including, end.
   * @param {number} start
   * @param {number} end
   * @returns {RangeSet} The set.
   */
  addRange(start, end) {
    validateRange(start, end);
    if (start < end) this.#store.add(toInteger(start), toInteger(end));
    return this;
  }

  /**
   * Removes an integer.
   * @param {number} value
   * @returns {boolean} Whether the integer was in the set.
   */
  delete(value) {
    if (!this.has(value)) return false;
    value = toInteger(value);
    this.#store.delete(value, value + kOne);
    return true;
  }

  /**
   * Removes the integers from start up to, but not including, end.
   * @param {number} start
   * @param {number} end
   * @returns {RangeSet} The set.
   */
  deleteRange(start, end) {
    validateRange(start, end);
    if (start < end) this.#store.delete(toInteger(start), toInteger(end));
    return this;
  }

  /** Removes all integers. */
  clear() {
    this.#store.clear();
  }

  /**
   * @param {number} value
   * @returns {boolean} Whether the integer is in the set.
   */
  has(value) {
    return isInteger(value) && this.#store.contains(value);
  }

  /**
   * @param {number} start
   * @param {number} end
   * @returns {boolean} Whether every integer from start up to, but not
   *   including, end is in the set.
   */
  hasRange(start, end) {
    validateRange(start, end);
    if (start === end) return true;
    const store = this.#store;
    return store.locate(start) &&
      end <= store.chunks[store.chunk].ends[store.index];
  }

  /**
   * @param {number} start
   * @param {number} end
   * @returns {boolean} Whether any integer from start up to, but not including,
   *   end is in the set.
   */
  overlaps(start, end) {
    validateRange(start, end);
    if (start === end) return false;
    // Any of them that is in the set is at or before end - 1, so it is in the
    // last range that starts there, unless that range ends before start.
    const store = this.#store;
    return store.locate(end - kOne) &&
      start < store.chunks[store.chunk].ends[store.index];
  }

  /**
   * @param {number} value
   * @returns {[number, number] | undefined} The [start, end] range that the
   *   integer is in.
   */
  rangeOf(value) {
    if (!this.has(value)) return undefined;
    const { chunk, chunks, index } = this.#store;
    return [chunks[chunk].starts[index], chunks[chunk].ends[index]];
  }

  /** @returns {[number, number] | undefined} The first [start, end] range. */
  first() {
    const { chunks, size } = this.#store;
    if (size === 0) return undefined;
    return [chunks[0].starts[0], chunks[0].ends[0]];
  }

  /** @returns {[number, number] | undefined} The last [start, end] range. */
  last() {
    const { chunks, size } = this.#store;
    if (size === 0) return undefined;
    const { starts, ends, length } = chunks[chunks.length - 1];
    return [starts[length - 1], ends[length - 1]];
  }

  /**
   * Counts the integers in the set, in time proportional to the number of
   * ranges.
   * @returns {number}
   */
  count() {
    const { chunks } = this.#store;
    let count = kZero;
    for (let c = 0; c < chunks.length; c++) {
      const { starts, ends, length } = chunks[c];
      for (let i = 0; i < length; i++) count += ends[i] - starts[i];
    }
    return count;
  }

  /**
   * Returns the parts of the range from start to end that are in the set, in
   * order.
   * @param {number} start
   * @param {number} end
   * @returns {Iterator<[number, number]>} [start, end] ranges.
   */
  ranges(start, end) {
    validateRange(start, end);
    return new RangeSetIterator(this.#store, kRanges,
                                toInteger(start), toInteger(end));
  }

  /**
   * Returns the parts of the range from start to end that are not in the set,
   * in order.
   * @param {number} start
   * @param {number} end
   * @returns {Iterator<[number, number]>} [start, end] ranges.
   */
  gaps(start, end) {
    validateRange(start, end);
    return new RangeSetIterator(this.#store, kGaps,
                                toInteger(start), toInteger(end));
  }

  #storeOf(other) {
    if (typeof other !== 'object' || other === null || !(#store in other)) {
      throw new ERR_INVALID_ARG_TYPE('other', 'RangeSet', other);
    }
    return other.#store;
  }

  #combine(other, operation) {
    const store = this.#storeOf(other);
    const result = new RangeSet();
    combine(this.#store, store, operation, result.#store);
    return result;
  }

  /**
   * @param {RangeSet} other
   * @returns {RangeSet} A new set with the integers that are in either set.
   */
  union(other) {
    return this.#combine(other, kUnion);
  }

  /**
   * @param {RangeSet} other
   * @returns {RangeSet} A new set with the integers that are in both sets.
   */
  intersection(other) {
    return this.#combine(other, kIntersection);
  }

  /**
   * @param {RangeSet} other
   * @returns {RangeSet} A new set with the integers of this set that are not in
   *   other.
   */
  difference(other) {
    return this.#combine(other, kDifference);
  }

  /**
   * @param {RangeSet} other
   * @returns {RangeSet} A new set with the integers that are in exactly one of
   *   the sets.
   */
  symmetricDifference(other) {
    return this.#combine(other, kSymmetricDifference);
  }

  /**
   * @param {RangeSet} other
   * @returns {boolean} Whether every integer of this set is in other.
   */
  isSubsetOf(other) {
    return combine(this.#store, this.#storeOf(other), kDifference);
  }

  /**
   * @param {RangeSet} other
   * @returns {boolean} Whether every integer of other is in this set.
   */
  isSupersetOf(other) {
    return combine(this.#store, this.#storeOf(other), kReverseDifference);
  }

  /**
   * @param {RangeSet} other
   * @returns {boolean} Whether the sets have no integers in common.
   */
  isDisjointFrom(other) {
    return combine(this.#store, this.#storeOf(other), kIntersection);
  }

  /**
   * @returns {Array<[number, number]>} The [start, end] ranges, in order.
   */
  toArray() {
    const { chunks } = this.#store;
    const array = [];
    for (let c = 0; c < chunks.length; c++) {
      const { starts, ends, length } = chunks[c];
      for (let i = 0; i < length; i++) {
        ArrayPrototypePush(array, [starts[i], ends[i]]);
      }
    }
    return array;
  }

  /**
   * Calls callback(start, end, set) for each range, in order.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    forEachRange(new RangeSetIterator(this.#store, kRanges), callback, thisArg,
                 this);
  }

  /** @returns {Iterator<[number, number]>} The [start, end] ranges, in order. */
  values() {
    return new RangeSetIterator(this.#store, kRanges);
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectStructure('RangeSet', this.#store.size, this.toArray(),
                            depth, options, inspect);
  }
}

defineMethodAlias(RangeSet, SymbolIterator, 'values');
setToStringTag(RangeSet, 'RangeSet');

module.exports = {
  IntervalTree,
  RangeSet,
};
