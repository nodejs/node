'use strict';

const {
  ArrayPrototypeSlice,
  ArrayPrototypeToSpliced,
  FunctionPrototypeCall,
  Int32Array,
  MathImul,
  MathRandom,
  ObjectIs,
  SafeMap,
  SafeSet,
  SafeWeakMap,
  StringPrototypeIndexOf,
  StringPrototypeSlice,
  Symbol,
  SymbolIterator,
  SymbolKeyFor,
  TypedArrayPrototypeGetBuffer,
  TypedArrayPrototypeSlice,
  Uint8Array,
} = require('./internal/primordials');

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
  },
} = require('./internal/errors');
const {
  validateFunction,
} = require('./internal/validators');
const {
  fmix,
  hashes,
  sipHash,
  sipHashBigInt,
  sipHashNumber,
} = require('./internal/hash');
const {
  customInspectSymbol,
} = require('./internal/util');
const {
  defineMethodAlias,
  kEntries,
  kKeys,
  kValues,
  sameValueZero,
  setToStringTag,
  setupIteratorClass,
} = require('./internal/collections');

const {
  PersistentList,
  PersistentListBuilder,
} = require('./internal/persistent_list');

// ---------------------------------------------------------------------------
// Hashing
//
// Keys are hashed to 32 bits so that keys that are the same by SameValueZero
// get the same hash. Strings, bigints and numbers that are not 32-bit integers
// are hashed with SipHash-1-3, with keys that are chosen at random for each
// process, so that untrusted keys can't be chosen to collide. That also holds
// for someone who can see the order in which a map iterates.
//
// 32-bit integers are scrambled by fmix(), which is faster and is a bijection,
// so no two of them share a hash.
//
// Objects, functions and symbols that are not registered with Symbol.for()
// are hashed by identity: they get the next value of a counter, scrambled by
// fmix(), so no two of them share a hash until 2 ** 32 of them have been
// hashed. Registered symbols can't be held weakly, so they are hashed by their
// key.

const random = randomBytes(80);
const kStringKey = TypedArrayPrototypeSlice(random, 0, 16);
const kSymbolKey = TypedArrayPrototypeSlice(random, 16, 32);
const kNumberKey = TypedArrayPrototypeSlice(random, 32, 48);
const kBigIntKey = TypedArrayPrototypeSlice(random, 48, 64);
const seeds = new Int32Array(
  TypedArrayPrototypeGetBuffer(TypedArrayPrototypeSlice(random, 64, 80)));
const kIntegerSeed = seeds[0];
const kIdentitySeed = seeds[1];
const kSeed = seeds[2];
const kNullHash = fmix(kSeed ^ 0x3c6ef372);
const kUndefinedHash = fmix(kSeed ^ 0x2545f491);
const kTrueHash = fmix(kSeed ^ 0x0b4611a5);
const kFalseHash = fmix(kSeed ^ 0x7f4a7c15);

const identityHashes = new SafeWeakMap();
let identityCounter = 0;

function randomBytes(size) {
  const bytes = new Uint8Array(size);
  try {
    require('node:crypto').randomFillSync(bytes);
  } catch {
    // Node.js was built without crypto. The values of Math.random() can be
    // predicted from others, but nothing better is available.
    for (let i = 0; i < size; i++) bytes[i] = MathRandom() * 256;
  }
  return bytes;
}

function hashString(string, key) {
  sipHash(string, key);
  return hashes[0];
}

function hashNumber(number) {
  // Also covers -0, as (-0 | 0) is 0.
  if ((number | 0) === number) return fmix(kIntegerSeed ^ number);
  sipHashNumber(number, kNumberKey);
  return hashes[0];
}

function hashBigInt(bigint) {
  sipHashBigInt(bigint, kBigIntKey);
  return hashes[0];
}

function hashIdentity(key) {
  let h = identityHashes.get(key);
  if (h === undefined) {
    h = fmix(kIdentitySeed ^ ++identityCounter);
    identityHashes.set(key, h);
  }
  return h;
}

function hashSymbol(key) {
  const name = SymbolKeyFor(key);
  if (name === undefined) return hashIdentity(key);
  return hashString(name, kSymbolKey);
}

function hash(key) {
  switch (typeof key) {
    case 'string': return hashString(key, kStringKey);
    case 'number': return hashNumber(key);
    case 'object': return key === null ? kNullHash : hashIdentity(key);
    case 'function': return hashIdentity(key);
    case 'symbol': return hashSymbol(key);
    case 'boolean': return key ? kTrueHash : kFalseHash;
    case 'bigint': return hashBigInt(key);
    default: return kUndefinedHash;
  }
}

// ---------------------------------------------------------------------------
// Trie nodes
//
// The trie is a CHAMP (compressed hash-array mapped prefix tree), a variant of
// the HAMT. Each level consumes 5 bits of the hash, starting with the low
// bits. A node has two 32-bit bitmaps: datamap marks the slots that hold an
// entry inline, and nodemap the slots that hold a child node. content holds
// the inline entries, in slot order, followed by the child nodes, in slot
// order. An entry is `stride` items: [key, value] in a map (stride 2) and
// [key] in a set (stride 1), so maps and sets share all of the code below.
//
// Below the last level (shift 30, which consumes the 2 remaining bits), keys
// whose hashes are equal go into a collision node: a node with both bitmaps
// 0 and its entries, in insertion order, in content.
//
// The trie is kept in canonical form: a child node always holds at least two
// entries, so deleting an entry from a child that leaves a single entry moves
// that entry up into the parent. That keeps lookups short and lets two tries
// with the same entries have the same shape.
//
// A node is owned by the builder that created it, or by no one. A builder
// mutates the nodes it owns in place, and copies the others (path copying).
// freeze() gives the builder a new owner, so the nodes of a frozen map are
// never mutated again.

const kMaxShift = 30;
const kBits = 5;

class Node {
  constructor(datamap, nodemap, content, owner) {
    this.datamap = datamap;
    this.nodemap = nodemap;
    this.content = content;
    this.owner = owner;
  }
}

const kEmptyNode = new Node(0, 0, [], undefined);

function bitCount(x) {
  x -= (x >>> 1) & 0x55555555;
  x = (x & 0x33333333) + ((x >>> 2) & 0x33333333);
  x = (x + (x >>> 4)) & 0x0f0f0f0f;
  return MathImul(x, 0x01010101) >>> 24;
}

// The number of content items that are entries rather than child nodes.
function dataLength(node, stride) {
  if (node.nodemap === 0 && node.datamap === 0) return node.content.length;
  return bitCount(node.datamap) * stride;
}

// Set by insert() and remove(), so that they don't need to return a pair.
let changedSize = false;
// What lookup() returns for a key that is not in the trie.
const kNotFound = Symbol('kNotFound');

/**
 * Returns the last item of the entry for key, which is its value in a map and
 * the key itself in a set, or kNotFound.
 * @returns {any}
 */
function lookup(node, key, h, stride) {
  for (let shift = 0; shift <= kMaxShift; shift += kBits) {
    const bit = 1 << ((h >>> shift) & 31);
    if ((node.datamap & bit) !== 0) {
      const i = bitCount(node.datamap & (bit - 1)) * stride;
      if (!sameValueZero(node.content[i], key)) return kNotFound;
      return node.content[i + stride - 1];
    }
    if ((node.nodemap & bit) === 0) return kNotFound;
    node = node.content[bitCount(node.datamap) * stride +
                        bitCount(node.nodemap & (bit - 1))];
  }
  const content = node.content;
  for (let i = 0; i < content.length; i += stride) {
    if (sameValueZero(content[i], key)) return content[i + stride - 1];
  }
  return kNotFound;
}

function isOwned(node, owner) {
  return owner !== undefined && node.owner === owner;
}

// Returns node with its bitmaps and content replaced, mutating it if it is
// owned.
function replaceNode(node, datamap, nodemap, content, owner) {
  if (isOwned(node, owner)) {
    node.datamap = datamap;
    node.nodemap = nodemap;
    node.content = content;
    return node;
  }
  return new Node(datamap, nodemap, content, owner);
}

function setSlot(node, index, item, owner) {
  if (isOwned(node, owner)) {
    node.content[index] = item;
    return node;
  }
  const content = ArrayPrototypeSlice(node.content);
  content[index] = item;
  return new Node(node.datamap, node.nodemap, content, owner);
}

// Copies src[from..to) to the end of dst. Appending at dst.length keeps dst
// packed.
function copyInto(dst, src, from, to) {
  for (let i = from; i < to; i++) dst[dst.length] = src[i];
}

// Inserts an entry at content index i.
function insertEntry(node, datamap, i, key, value, stride, owner) {
  const src = node.content;
  if (isOwned(node, owner)) {
    // Move the items after i up by stride, in place.
    for (let k = src.length - 1; k >= i; k--) src[k + stride] = src[k];
    src[i] = key;
    if (stride === 2) src[i + 1] = value;
    node.datamap = datamap;
    return node;
  }
  // Copies are made at their exact size: an array that grows as items are
  // appended is copied each time, and is left with unused capacity.
  const content = stride === 2 ?
    ArrayPrototypeToSpliced(src, i, 0, key, value) :
    ArrayPrototypeToSpliced(src, i, 0, key);
  return replaceNode(node, datamap, node.nodemap, content, owner);
}

// Removes the entry at content index i.
function removeEntry(node, datamap, i, stride, owner) {
  const src = node.content;
  if (isOwned(node, owner)) {
    const length = src.length - stride;
    for (let k = i; k < length; k++) src[k] = src[k + stride];
    src.length = length;
    node.datamap = datamap;
    return node;
  }
  const content = ArrayPrototypeSlice(src, 0, src.length - stride);
  for (let k = i; k < content.length; k++) content[k] = src[k + stride];
  return replaceNode(node, datamap, node.nodemap, content, owner);
}

// Replaces the entry at content index i, in the slot for bit, with a child.
function entryToNode(node, bit, i, child, stride, owner) {
  const src = node.content;
  const datamap = node.datamap ^ bit;
  const nodemap = node.nodemap | bit;
  const j = (bitCount(node.datamap) * stride) +
            bitCount(node.nodemap & (bit - 1));
  if (isOwned(node, owner)) {
    // The entry at i is replaced by the child at j - stride: move the items
    // between them down by stride, then drop stride - 1 items at the end.
    for (let k = i; k < j - stride; k++) src[k] = src[k + stride];
    src[j - stride] = child;
    for (let k = j - stride + 1; k < src.length - stride + 1; k++) {
      src[k] = src[k + stride - 1];
    }
    src.length -= stride - 1;
    node.datamap = datamap;
    node.nodemap = nodemap;
    return node;
  }
  // The same moves as above, in a copy.
  const content = ArrayPrototypeSlice(src, 0, src.length - stride + 1);
  for (let k = i; k < j - stride; k++) content[k] = src[k + stride];
  content[j - stride] = child;
  for (let k = j - stride + 1; k < content.length; k++) {
    content[k] = src[k + stride - 1];
  }
  return replaceNode(node, datamap, nodemap, content, owner);
}

// Replaces the child at content index j, in the slot for bit, with the only
// entry of that child.
function nodeToEntry(node, bit, j, child, stride, owner) {
  const src = node.content;
  const datamap = node.datamap | bit;
  const nodemap = node.nodemap ^ bit;
  const i = bitCount(node.datamap & (bit - 1)) * stride;
  const content = [];
  copyInto(content, src, 0, i);
  content[content.length] = child.content[0];
  if (stride === 2) content[content.length] = child.content[1];
  copyInto(content, src, i, j);
  copyInto(content, src, j + 1, src.length);
  return replaceNode(node, datamap, nodemap, content, owner);
}

// Creates the subtrie for two entries whose hashes are equal in the bits
// before shift.
function merge(k1, v1, h1, k2, v2, h2, shift, stride, owner) {
  if (shift > kMaxShift) {
    const content = stride === 2 ? [k1, v1, k2, v2] : [k1, k2];
    return new Node(0, 0, content, owner);
  }
  const f1 = (h1 >>> shift) & 31;
  const f2 = (h2 >>> shift) & 31;
  if (f1 === f2) {
    const child = merge(k1, v1, h1, k2, v2, h2, shift + kBits, stride, owner);
    return new Node(0, 1 << f1, [child], owner);
  }
  let content;
  if (stride === 2) {
    content = f1 < f2 ? [k1, v1, k2, v2] : [k2, v2, k1, v1];
  } else {
    content = f1 < f2 ? [k1, k2] : [k2, k1];
  }
  return new Node((1 << f1) | (1 << f2), 0, content, owner);
}

// Like Map and Set, store -0 as +0.
function normalizeKey(key) {
  return key === 0 ? 0 : key;
}

// Returns the node with key set to value. Returns node itself if nothing
// changed or if node is owned and was mutated in place. Sets changedSize if
// the key was added.
function insert(node, shift, h, key, value, stride, owner) {
  const content = node.content;
  if (shift > kMaxShift) {
    for (let i = 0; i < content.length; i += stride) {
      if (sameValueZero(content[i], key)) {
        if (stride === 1 || ObjectIs(content[i + 1], value)) return node;
        return setSlot(node, i + 1, value, owner);
      }
    }
    changedSize = true;
    return insertEntry(node, 0, content.length, key, value, stride, owner);
  }
  const bit = 1 << ((h >>> shift) & 31);
  const datamap = node.datamap;
  if ((datamap & bit) !== 0) {
    const i = bitCount(datamap & (bit - 1)) * stride;
    const existing = content[i];
    if (sameValueZero(existing, key)) {
      if (stride === 1 || ObjectIs(content[i + 1], value)) return node;
      return setSlot(node, i + 1, value, owner);
    }
    changedSize = true;
    const child = merge(existing, stride === 2 ? content[i + 1] : undefined,
                        hash(existing), key, value, h, shift + kBits, stride,
                        owner);
    return entryToNode(node, bit, i, child, stride, owner);
  }
  if ((node.nodemap & bit) !== 0) {
    const j = (bitCount(datamap) * stride) +
              bitCount(node.nodemap & (bit - 1));
    const child = content[j];
    const updated = insert(child, shift + kBits, h, key, value, stride, owner);
    if (updated === child) return node;
    return setSlot(node, j, updated, owner);
  }
  changedSize = true;
  return insertEntry(node, datamap | bit, bitCount(datamap & (bit - 1)) * stride,
                     key, value, stride, owner);
}

// Returns the node without key. Returns node itself if key was not found or
// if node is owned and was mutated in place. Sets changedSize if the key was
// removed.
function remove(node, shift, h, key, stride, owner) {
  const content = node.content;
  if (shift > kMaxShift) {
    for (let i = 0; i < content.length; i += stride) {
      if (sameValueZero(content[i], key)) {
        changedSize = true;
        return removeEntry(node, 0, i, stride, owner);
      }
    }
    return node;
  }
  const bit = 1 << ((h >>> shift) & 31);
  const datamap = node.datamap;
  if ((datamap & bit) !== 0) {
    const i = bitCount(datamap & (bit - 1)) * stride;
    if (!sameValueZero(content[i], key)) return node;
    changedSize = true;
    return removeEntry(node, datamap ^ bit, i, stride, owner);
  }
  if ((node.nodemap & bit) !== 0) {
    const j = (bitCount(datamap) * stride) +
              bitCount(node.nodemap & (bit - 1));
    const child = content[j];
    const updated = remove(child, shift + kBits, h, key, stride, owner);
    if (!changedSize) return node;
    // An owned child may have been mutated in place, so check its size even
    // if it is the same node.
    if (updated.nodemap === 0 && updated.content.length === stride) {
      return nodeToEntry(node, bit, j, updated, stride, owner);
    }
    if (updated === child) return node;
    return setSlot(node, j, updated, owner);
  }
  return node;
}

// Calls fn(key, value) for each entry, in iteration order.
function forEachEntry(node, stride, fn) {
  const content = node.content;
  const end = dataLength(node, stride);
  for (let i = 0; i < end; i += stride) {
    fn(content[i], stride === 2 ? content[i + 1] : content[i]);
  }
  for (let j = end; j < content.length; j++) {
    forEachEntry(content[j], stride, fn);
  }
}

// Iterates over the entries of a trie. The trie can't change, so iteration
// is a depth-first walk with an explicit stack: the entries of a node, then
// the entries of each of its children.
class TrieIterator {
  // The deepest path is the 7 levels at shifts 0, 5, ..., 30 and a collision
  // node.
  #nodes = [undefined, undefined, undefined, undefined,
            undefined, undefined, undefined, undefined];
  #positions = [0, 0, 0, 0, 0, 0, 0, 0];
  #depth = 0;
  #stride = 0;
  #kind = 0;

  constructor(root, stride, kind) {
    this.#nodes[0] = root;
    this.#stride = stride;
    this.#kind = kind;
  }

  next() {
    let depth = this.#depth;
    if (depth < 0) return { value: undefined, done: true };
    const nodes = this.#nodes;
    const positions = this.#positions;
    const stride = this.#stride;
    for (;;) {
      const node = nodes[depth];
      const content = node.content;
      const i = positions[depth];
      const end = dataLength(node, stride);
      if (i < end) {
        positions[depth] = i + stride;
        this.#depth = depth;
        const key = content[i];
        const value = stride === 2 ? content[i + 1] : key;
        if (this.#kind === kValues) return { value, done: false };
        if (this.#kind === kKeys) return { value: key, done: false };
        return { value: [key, value], done: false };
      }
      if (i < content.length) {
        positions[depth] = i + 1;
        depth++;
        nodes[depth] = content[i];
        positions[depth] = 0;
        continue;
      }
      nodes[depth] = undefined;
      if (--depth < 0) {
        this.#depth = -1;
        return { value: undefined, done: true };
      }
    }
  }
}

setupIteratorClass(TrieIterator, 'Persistent Iterator');

function inspectTrie(name, size, root, stride, depth, options, inspect) {
  if (depth < 0) return options.stylize(`[${name}]`, 'special');
  const opts = {
    ...options,
    depth: options.depth == null ? null : options.depth - 1,
  };
  let text;
  if (stride === 2) {
    const map = new SafeMap();
    forEachEntry(root, 2, (key, value) => map.set(key, value));
    text = inspect(map, opts);
  } else {
    const set = new SafeSet();
    forEachEntry(root, 1, (key) => set.add(key));
    text = inspect(set, opts);
  }
  // Drop the "SafeMap(n) [Map] " prefix.
  return `${name}(${size}) ${StringPrototypeSlice(text,
                                                  StringPrototypeIndexOf(text, '{'))}`;
}

function validateEntry(entry) {
  if (typeof entry !== 'object' || entry === null) {
    throw new ERR_INVALID_ARG_TYPE('entry', 'object', entry);
  }
}

// ---------------------------------------------------------------------------
// PersistentMap

// Accessors for private state, set in the static blocks.
let createMap;
let mapRoot;
let createMapBuilder;
let createSet;
let setRoot;
let createSetBuilder;

/**
 * An immutable map. set() and delete() return a new map that shares most of
 * its structure with the original.
 */
class PersistentMap {
  #root = kEmptyNode;
  #size = 0;

  /**
   * @param {Iterable<[any, any]>} [entries]
   */
  constructor(entries) {
    if (entries != null) {
      const builder = createMapBuilder(kEmptyNode, 0, undefined);
      for (const entry of entries) {
        validateEntry(entry);
        builder.set(entry[0], entry[1]);
      }
      this.#root = mapRoot(builder.freeze());
      this.#size = builder.size;
    }
  }

  /**
   * @param {Iterable<[any, any]>} entries
   * @returns {PersistentMap}
   */
  static from(entries) {
    return new PersistentMap(entries);
  }

  /** @type {number} */
  get size() {
    return this.#size;
  }

  /**
   * @param {any} key
   * @returns {any} The value for key, or undefined.
   */
  get(key) {
    const value = lookup(this.#root, key, hash(key), 2);
    return value === kNotFound ? undefined : value;
  }

  /**
   * @param {any} key
   * @returns {boolean}
   */
  has(key) {
    return lookup(this.#root, key, hash(key), 2) !== kNotFound;
  }

  /**
   * Returns a map in which key is set to value.
   * @param {any} key
   * @param {any} value
   * @returns {PersistentMap} this, if key is already set to value.
   */
  set(key, value) {
    key = normalizeKey(key);
    changedSize = false;
    const root = insert(this.#root, 0, hash(key), key, value, 2, undefined);
    if (root === this.#root) return this;
    return createMap(root, changedSize ? this.#size + 1 : this.#size);
  }

  /**
   * Returns a map without key.
   * @param {any} key
   * @returns {PersistentMap} this, if key is not in the map.
   */
  delete(key) {
    changedSize = false;
    const root = remove(this.#root, 0, hash(key), key, 2, undefined);
    if (!changedSize) return this;
    return createMap(root, this.#size - 1);
  }

  /**
   * Returns a builder that starts with the entries of this map.
   * @returns {PersistentMapBuilder}
   */
  asMutable() {
    return createMapBuilder(this.#root, this.#size, this);
  }

  /**
   * Calls fn with a builder that starts with the entries of this map, and
   * returns the map that it builds.
   * @param {(builder: PersistentMapBuilder) => void} fn
   * @returns {PersistentMap} this, if fn changed nothing.
   */
  withMutations(fn) {
    validateFunction(fn, 'fn');
    const builder = this.asMutable();
    fn(builder);
    return builder.freeze();
  }

  /**
   * Calls callback(value, key, map) for each entry.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    forEachEntry(this.#root, 2, (key, value) => {
      FunctionPrototypeCall(callback, thisArg, value, key, this);
    });
  }

  /** @returns {Iterator<any>} */
  keys() {
    return new TrieIterator(this.#root, 2, kKeys);
  }

  /** @returns {Iterator<any>} */
  values() {
    return new TrieIterator(this.#root, 2, kValues);
  }

  /** @returns {Iterator<[any, any]>} */
  entries() {
    return new TrieIterator(this.#root, 2, kEntries);
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectTrie('PersistentMap', this.#size, this.#root, 2,
                       depth, options, inspect);
  }

  static {
    createMap = (root, size) => {
      const map = new PersistentMap();
      map.#root = root;
      map.#size = size;
      return map;
    };
    mapRoot = (map) => map.#root;
  }
}

defineMethodAlias(PersistentMap, SymbolIterator, 'entries');
setToStringTag(PersistentMap, 'PersistentMap');

/**
 * A mutable map that builds a PersistentMap. It mutates the trie nodes that
 * it created in place, so a batch of updates is much faster than the same
 * updates on a PersistentMap.
 */
class PersistentMapBuilder {
  #root = kEmptyNode;
  #size = 0;
  #owner = {};
  // The map that the builder started from, while it is unchanged.
  #source = undefined;

  /** @type {number} */
  get size() {
    return this.#size;
  }

  /**
   * @param {any} key
   * @returns {any}
   */
  get(key) {
    const value = lookup(this.#root, key, hash(key), 2);
    return value === kNotFound ? undefined : value;
  }

  /**
   * @param {any} key
   * @returns {boolean}
   */
  has(key) {
    return lookup(this.#root, key, hash(key), 2) !== kNotFound;
  }

  /**
   * @param {any} key
   * @param {any} value
   * @returns {PersistentMapBuilder} this
   */
  set(key, value) {
    key = normalizeKey(key);
    changedSize = false;
    const root = this.#root;
    this.#root = insert(root, 0, hash(key), key, value, 2, this.#owner);
    if (changedSize) this.#size++;
    // While the builder holds the source map's root, which it doesn't own,
    // any change replaces the root.
    if (this.#root !== root) this.#source = undefined;
    return this;
  }

  /**
   * @param {any} key
   * @returns {boolean} Whether key was in the map.
   */
  delete(key) {
    changedSize = false;
    this.#root = remove(this.#root, 0, hash(key), key, 2, this.#owner);
    if (!changedSize) return false;
    this.#size--;
    this.#source = undefined;
    return true;
  }

  /**
   * Returns a PersistentMap with the entries of the builder. The builder can
   * still be used, and later changes don't affect the returned map.
   * @returns {PersistentMap}
   */
  freeze() {
    // The nodes created so far now belong to the map.
    this.#owner = {};
    const source = this.#source;
    if (source !== undefined) return source;
    const map = createMap(this.#root, this.#size);
    this.#source = map;
    return map;
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectTrie('PersistentMapBuilder', this.#size, this.#root, 2,
                       depth, options, inspect);
  }

  static {
    createMapBuilder = (root, size, source) => {
      const builder = new PersistentMapBuilder();
      builder.#root = root;
      builder.#size = size;
      builder.#source = source;
      return builder;
    };
  }
}

setToStringTag(PersistentMapBuilder, 'PersistentMapBuilder');

// ---------------------------------------------------------------------------
// PersistentSet

/**
 * An immutable set. add() and delete() return a new set that shares most of
 * its structure with the original.
 */
class PersistentSet {
  #root = kEmptyNode;
  #size = 0;

  /**
   * @param {Iterable<any>} [values]
   */
  constructor(values) {
    if (values != null) {
      const builder = createSetBuilder(kEmptyNode, 0, undefined);
      for (const value of values) builder.add(value);
      this.#root = setRoot(builder.freeze());
      this.#size = builder.size;
    }
  }

  /**
   * @param {Iterable<any>} values
   * @returns {PersistentSet}
   */
  static from(values) {
    return new PersistentSet(values);
  }

  /** @type {number} */
  get size() {
    return this.#size;
  }

  /**
   * @param {any} value
   * @returns {boolean}
   */
  has(value) {
    return lookup(this.#root, value, hash(value), 1) !== kNotFound;
  }

  /**
   * Returns a set that includes value.
   * @param {any} value
   * @returns {PersistentSet} this, if value is already in the set.
   */
  add(value) {
    value = normalizeKey(value);
    changedSize = false;
    const root = insert(this.#root, 0, hash(value), value, undefined, 1,
                        undefined);
    if (!changedSize) return this;
    return createSet(root, this.#size + 1);
  }

  /**
   * Returns a set without value.
   * @param {any} value
   * @returns {PersistentSet} this, if value is not in the set.
   */
  delete(value) {
    changedSize = false;
    const root = remove(this.#root, 0, hash(value), value, 1, undefined);
    if (!changedSize) return this;
    return createSet(root, this.#size - 1);
  }

  /**
   * Returns a builder that starts with the values of this set.
   * @returns {PersistentSetBuilder}
   */
  asMutable() {
    return createSetBuilder(this.#root, this.#size, this);
  }

  /**
   * @param {(builder: PersistentSetBuilder) => void} fn
   * @returns {PersistentSet} this, if fn changed nothing.
   */
  withMutations(fn) {
    validateFunction(fn, 'fn');
    const builder = this.asMutable();
    fn(builder);
    return builder.freeze();
  }

  /**
   * Calls callback(value, value, set) for each value.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    forEachEntry(this.#root, 1, (value) => {
      FunctionPrototypeCall(callback, thisArg, value, value, this);
    });
  }

  /** @returns {Iterator<any>} */
  values() {
    return new TrieIterator(this.#root, 1, kValues);
  }

  /** @returns {Iterator<[any, any]>} */
  entries() {
    return new TrieIterator(this.#root, 1, kEntries);
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectTrie('PersistentSet', this.#size, this.#root, 1,
                       depth, options, inspect);
  }

  static {
    createSet = (root, size) => {
      const set = new PersistentSet();
      set.#root = root;
      set.#size = size;
      return set;
    };
    setRoot = (set) => set.#root;
  }
}

defineMethodAlias(PersistentSet, 'keys', 'values');
defineMethodAlias(PersistentSet, SymbolIterator, 'values');
setToStringTag(PersistentSet, 'PersistentSet');

/**
 * A mutable set that builds a PersistentSet.
 */
class PersistentSetBuilder {
  #root = kEmptyNode;
  #size = 0;
  #owner = {};
  #source = undefined;

  /** @type {number} */
  get size() {
    return this.#size;
  }

  /**
   * @param {any} value
   * @returns {boolean}
   */
  has(value) {
    return lookup(this.#root, value, hash(value), 1) !== kNotFound;
  }

  /**
   * @param {any} value
   * @returns {PersistentSetBuilder} this
   */
  add(value) {
    value = normalizeKey(value);
    changedSize = false;
    this.#root = insert(this.#root, 0, hash(value), value, undefined, 1,
                        this.#owner);
    if (changedSize) {
      this.#size++;
      this.#source = undefined;
    }
    return this;
  }

  /**
   * @param {any} value
   * @returns {boolean} Whether value was in the set.
   */
  delete(value) {
    changedSize = false;
    this.#root = remove(this.#root, 0, hash(value), value, 1, this.#owner);
    if (!changedSize) return false;
    this.#size--;
    this.#source = undefined;
    return true;
  }

  /**
   * Returns a PersistentSet with the values of the builder. The builder can
   * still be used, and later changes don't affect the returned set.
   * @returns {PersistentSet}
   */
  freeze() {
    this.#owner = {};
    const source = this.#source;
    if (source !== undefined) return source;
    const set = createSet(this.#root, this.#size);
    this.#source = set;
    return set;
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectTrie('PersistentSetBuilder', this.#size, this.#root, 1,
                       depth, options, inspect);
  }

  static {
    createSetBuilder = (root, size, source) => {
      const builder = new PersistentSetBuilder();
      builder.#root = root;
      builder.#size = size;
      builder.#source = source;
      return builder;
    };
  }
}

setToStringTag(PersistentSetBuilder, 'PersistentSetBuilder');

module.exports = {
  PersistentList,
  PersistentListBuilder,
  PersistentMap,
  PersistentMapBuilder,
  PersistentSet,
  PersistentSetBuilder,
};
