'use strict';

const {
  ArrayPrototypePush,
  Int32Array,
  SafeMap,
  SymbolIterator,
  TypedArrayPrototypeFill,
  TypedArrayPrototypeSet,
  TypedArrayPrototypeSubarray,
} = require('./internal/primordials');

const {
  codes: {
    ERR_INVALID_STATE,
    ERR_OUT_OF_RANGE,
  },
} = require('./internal/errors');
const {
  validateInteger,
} = require('./internal/validators');
const {
  customInspectSymbol,
} = require('./internal/util');
const {
  defineMethodAlias,
  kMaxPowerOfTwo,
  setToStringTag,
  setupIteratorClass,
} = require('./internal/collections');

const kInitialCapacity = 16;

// Both classes keep a forest in an Int32Array. parent[x] is the parent of
// element x, or, when x is the root of its set, minus the number of elements
// in the set. Sets are merged by size (the smaller tree goes under the root of
// the larger one) and find() halves the path it follows, so that any sequence
// of operations takes nearly constant time per operation (inverse Ackermann).

function findRoot(parent, x) {
  let next = parent[x];
  while (next >= 0) {
    const grandparent = parent[next];
    if (grandparent < 0) return next;
    // Path halving: point x at its grandparent and continue from there.
    parent[x] = grandparent;
    x = grandparent;
    next = parent[x];
  }
  return x;
}

// Links the roots of two different sets, and returns the new root.
function link(parent, a, b) {
  const sizeA = parent[a];
  const sizeB = parent[b];
  // Sizes are negative: the larger set has the smaller value.
  if (sizeA <= sizeB) {
    parent[a] = sizeA + sizeB;
    parent[b] = a;
    return a;
  }
  parent[b] = sizeA + sizeB;
  parent[a] = b;
  return b;
}

function grow(parent, capacity, name) {
  if (capacity > kMaxPowerOfTwo) {
    throw new ERR_INVALID_STATE(`The ${name} is full`);
  }
  const grown = new Int32Array(capacity);
  TypedArrayPrototypeSet(grown, parent);
  return grown;
}

function throwInvalidElement(x, name, size) {
  validateInteger(x, name, 0);
  throw new ERR_OUT_OF_RANGE(name, `>= 0 and < ${size}`, x);
}

function capacityFor(size) {
  let capacity = kInitialCapacity;
  while (capacity < size) capacity *= 2;
  return capacity;
}

// Groups the elements 0 to size - 1 by set. Returns the elements ordered by
// set, the sets ordered by their smallest element, and the elements of a set
// in ascending order, with the offset at which each set starts.
function snapshotGroups(parent, size, count) {
  const setOfRoot = new Int32Array(size); // root -> set number + 1
  const setOfElement = new Int32Array(size);
  const offsets = new Int32Array(count + 1);
  let sets = 0;
  for (let x = 0; x < size; x++) {
    const root = findRoot(parent, x);
    let set = setOfRoot[root];
    if (set === 0) set = setOfRoot[root] = ++sets;
    setOfElement[x] = set - 1;
    offsets[set]++;
  }
  for (let set = 1; set <= count; set++) offsets[set] += offsets[set - 1];
  const members = new Int32Array(size);
  // Reuse setOfRoot as the cursor of each set.
  TypedArrayPrototypeSet(setOfRoot, TypedArrayPrototypeSubarray(offsets, 0, count));
  for (let x = 0; x < size; x++) {
    members[setOfRoot[setOfElement[x]]++] = x;
  }
  return { members, offsets, count };
}

// groups() does not follow the rules for Map iterators. It takes a snapshot of
// the sets when it is called, so later changes to the DisjointSet do not
// change what it returns. Each set is returned as a new Array.
class GroupsIterator {
  #members;
  #offsets;
  #count = 0;
  #keys;
  #index = 0;

  constructor(snapshot, keys) {
    this.#members = snapshot.members;
    this.#offsets = snapshot.offsets;
    this.#count = snapshot.count;
    this.#keys = keys;
  }

  next() {
    const index = this.#index;
    if (index >= this.#count) {
      this.#members = undefined;
      this.#keys = undefined;
      return { value: undefined, done: true };
    }
    this.#index = index + 1;
    const members = this.#members;
    const keys = this.#keys;
    const end = this.#offsets[index + 1];
    const group = [];
    for (let i = this.#offsets[index]; i < end; i++) {
      ArrayPrototypePush(group, keys === undefined ?
        members[i] : keys[members[i]]);
    }
    return { value: group, done: false };
  }
}

setupIteratorClass(GroupsIterator, 'DisjointSet Groups Iterator');

function inspectStructure(name, size, groups, depth, options, inspect) {
  if (depth < 0) return options.stylize(`[${name}]`, 'special');
  const opts = {
    ...options,
    depth: options.depth == null ? null : options.depth - 1,
  };
  return `${name}(${size}) ${inspect(groups, opts)}`;
}

function groupsArray(iterator) {
  const array = [];
  for (;;) {
    const { value, done } = iterator.next();
    if (done) return array;
    ArrayPrototypePush(array, value);
  }
}

/**
 * A partition of the integers 0 to size - 1 into disjoint sets (union-find).
 */
class DisjointSet {
  #parent;
  #size = 0;
  #count = 0;

  /**
   * Creates size elements, 0 to size - 1, each in its own set.
   * @param {number} [size]
   */
  constructor(size = 0) {
    validateInteger(size, 'size', 0, kMaxPowerOfTwo);
    this.#parent = new Int32Array(capacityFor(size));
    TypedArrayPrototypeFill(this.#parent, -1);
    this.#size = size;
    this.#count = size;
  }

  /**
   * The number of elements.
   * @type {number}
   */
  get size() {
    return this.#size;
  }

  /**
   * The number of sets.
   * @type {number}
   */
  get count() {
    return this.#count;
  }

  #check(x, name) {
    if (typeof x !== 'number' || (x >>> 0) !== x || x >= this.#size) {
      throwInvalidElement(x, name, this.#size);
    }
  }

  /**
   * Adds an element in a set of its own.
   * @returns {number} The new element, which is the previous size.
   */
  add() {
    const x = this.#size;
    if (x === this.#parent.length) {
      this.#parent = grow(this.#parent, x * 2, 'DisjointSet');
      TypedArrayPrototypeFill(this.#parent, -1, x);
    }
    this.#parent[x] = -1;
    this.#size = x + 1;
    this.#count++;
    return x;
  }

  /**
   * Returns the representative of the set that contains x. Two elements are
   * in the same set when they have the same representative. The
   * representative of a set can change when the set is merged with another.
   * @param {number} x
   * @returns {number}
   */
  find(x) {
    this.#check(x, 'x');
    // Turn -0 into 0.
    return findRoot(this.#parent, x | 0);
  }

  /**
   * Merges the sets that contain a and b.
   * @param {number} a
   * @param {number} b
   * @returns {boolean} false when a and b were already in the same set.
   */
  union(a, b) {
    this.#check(a, 'a');
    this.#check(b, 'b');
    const parent = this.#parent;
    const rootA = findRoot(parent, a);
    const rootB = findRoot(parent, b);
    if (rootA === rootB) return false;
    link(parent, rootA, rootB);
    this.#count--;
    return true;
  }

  /**
   * @param {number} a
   * @param {number} b
   * @returns {boolean} Whether a and b are in the same set.
   */
  connected(a, b) {
    this.#check(a, 'a');
    this.#check(b, 'b');
    const parent = this.#parent;
    return findRoot(parent, a) === findRoot(parent, b);
  }

  /**
   * @param {number} x
   * @returns {number} The number of elements in the set that contains x.
   */
  sizeOf(x) {
    this.#check(x, 'x');
    const parent = this.#parent;
    return -parent[findRoot(parent, x)];
  }

  /**
   * Returns the sets as they are now, as Arrays of elements. The sets are
   * ordered by their smallest element, and the elements of a set ascend.
   * @returns {Iterator<number[]>}
   */
  groups() {
    return new GroupsIterator(
      snapshotGroups(this.#parent, this.#size, this.#count), undefined);
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectStructure('DisjointSet', this.#size,
                            groupsArray(this.groups()),
                            depth, options, inspect);
  }
}

setToStringTag(DisjointSet, 'DisjointSet');

// keys() follows the rules for Map iterators. Keys are never removed, so an
// iterator visits every key in insertion order, including keys that are
// added before it is done. Once it has returned done, it stays done.
let keyedState;

class KeyedDisjointSetIterator {
  #set;
  #index = 0;

  constructor(set) {
    this.#set = set;
  }

  next() {
    const set = this.#set;
    if (set === undefined) return { value: undefined, done: true };
    const index = this.#index;
    if (index >= keyedState.size(set)) {
      this.#set = undefined;
      return { value: undefined, done: true };
    }
    this.#index = index + 1;
    return { value: keyedState.key(set, index), done: false };
  }
}

setupIteratorClass(KeyedDisjointSetIterator, 'KeyedDisjointSet Iterator');

/**
 * A partition of any values into disjoint sets (union-find). Keys are
 * compared with SameValueZero, as Map keys are.
 */
class KeyedDisjointSet {
  #ids = new SafeMap(); // key -> element
  #keys = []; // element -> key
  #parent = new Int32Array(kInitialCapacity);
  #count = 0;

  /**
   * Creates a KeyedDisjointSet with each key of an iterable in a set of its
   * own.
   * @param {Iterable<any>} [iterable]
   */
  constructor(iterable) {
    if (iterable != null) {
      for (const key of iterable) this.#idFor(key);
    }
  }

  /**
   * The number of keys.
   * @type {number}
   */
  get size() {
    return this.#keys.length;
  }

  /**
   * The number of sets.
   * @type {number}
   */
  get count() {
    return this.#count;
  }

  // Returns the element of key, adding key in a set of its own if needed.
  #idFor(key) {
    const existing = this.#ids.get(key);
    if (existing !== undefined) return existing;
    const keys = this.#keys;
    const x = keys.length;
    if (x === this.#parent.length) {
      this.#parent = grow(this.#parent, x * 2, 'KeyedDisjointSet');
    }
    this.#parent[x] = -1;
    // As in a Map, a key of -0 is stored as +0.
    if (key === 0) key = 0;
    this.#ids.set(key, x);
    ArrayPrototypePush(keys, key);
    this.#count++;
    return x;
  }

  /**
   * Adds key in a set of its own, unless it is already in the set.
   * @param {any} key
   * @returns {KeyedDisjointSet} The KeyedDisjointSet.
   */
  add(key) {
    this.#idFor(key);
    return this;
  }

  /**
   * @param {any} key
   * @returns {boolean}
   */
  has(key) {
    return this.#ids.has(key);
  }

  /**
   * Returns the representative key of the set that contains key.
   * @param {any} key
   * @returns {any} The representative, or undefined when key has not been
   *   added.
   */
  find(key) {
    const x = this.#ids.get(key);
    if (x === undefined) return undefined;
    return this.#keys[findRoot(this.#parent, x)];
  }

  /**
   * Merges the sets that contain a and b, first adding them if needed.
   * @param {any} a
   * @param {any} b
   * @returns {boolean} false when a and b were already in the same set.
   */
  union(a, b) {
    const x = this.#idFor(a);
    const y = this.#idFor(b);
    const parent = this.#parent;
    const rootA = findRoot(parent, x);
    const rootB = findRoot(parent, y);
    if (rootA === rootB) return false;
    link(parent, rootA, rootB);
    this.#count--;
    return true;
  }

  /**
   * @param {any} a
   * @param {any} b
   * @returns {boolean} Whether a and b have been added and are in the same
   *   set.
   */
  connected(a, b) {
    const x = this.#ids.get(a);
    if (x === undefined) return false;
    const y = this.#ids.get(b);
    if (y === undefined) return false;
    const parent = this.#parent;
    return findRoot(parent, x) === findRoot(parent, y);
  }

  /**
   * @param {any} key
   * @returns {number} The number of keys in the set that contains key, or 0
   *   when key has not been added.
   */
  sizeOf(key) {
    const x = this.#ids.get(key);
    if (x === undefined) return 0;
    const parent = this.#parent;
    return -parent[findRoot(parent, x)];
  }

  /** @returns {Iterator<any>} The keys, in insertion order. */
  keys() {
    return new KeyedDisjointSetIterator(this);
  }

  /**
   * Returns the sets as they are now, as Arrays of keys. The sets are
   * ordered by their first added key, and the keys of a set are in insertion
   * order.
   * @returns {Iterator<any[]>}
   */
  groups() {
    return new GroupsIterator(
      snapshotGroups(this.#parent, this.#keys.length, this.#count),
      this.#keys);
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectStructure('KeyedDisjointSet', this.#keys.length,
                            groupsArray(this.groups()),
                            depth, options, inspect);
  }

  static {
    // Not __proto__: null, which would put the object in dictionary mode,
    // where V8 cannot inline the accessors.
    keyedState = {
      size: (set) => set.#keys.length,
      key: (set, index) => set.#keys[index],
    };
  }
}

defineMethodAlias(KeyedDisjointSet, SymbolIterator, 'keys');
setToStringTag(KeyedDisjointSet, 'KeyedDisjointSet');

module.exports = {
  DisjointSet,
  KeyedDisjointSet,
};
