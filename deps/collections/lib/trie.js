'use strict';

const {
  ArrayIsArray,
  ArrayPrototypeJoin,
  ArrayPrototypePop,
  ArrayPrototypePush,
  ArrayPrototypeSplice,
  FunctionPrototypeCall,
  Int32Array,
  MapIteratorPrototypeNext,
  MapPrototypeClear,
  MapPrototypeDelete,
  MapPrototypeGet,
  MapPrototypeSet,
  MapPrototypeValues,
  ObjectCreate,
  RegExp,
  RegExpPrototypeExec,
  RegExpPrototypeGetDotAll,
  RegExpPrototypeGetIgnoreCase,
  RegExpPrototypeGetMultiline,
  RegExpPrototypeGetSource,
  RegExpPrototypeGetUnicode,
  RegExpPrototypeGetUnicodeSets,
  SafeMap,
  StringFromCharCode,
  StringPrototypeCharCodeAt,
  StringPrototypeIndexOf,
  StringPrototypeSlice,
  StringPrototypeSplit,
  StringPrototypeStartsWith,
  Symbol,
  SymbolIterator,
  TypedArrayPrototypeCopyWithin,
  TypedArrayPrototypeFill,
  TypedArrayPrototypeSet,
  TypedArrayPrototypeSubarray,
  Uint16Array,
  Uint8Array,
} = require('./internal/primordials');

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
    ERR_INVALID_RETURN_PROPERTY_VALUE,
    ERR_INVALID_RETURN_VALUE,
    ERR_INVALID_STATE,
  },
} = require('./internal/errors');
const {
  validateArray,
  validateFunction,
  validateObject,
  validateOneOf,
  validateString,
} = require('./internal/validators');
const {
  customInspectSymbol,
  kEmptyObject,
} = require('./internal/util');
const { isRegExp } = require('node:util/types');
const {
  allocateArray,
  defineMethodAlias,
  kEntries,
  kKeys,
  kValues,
  setToStringTag,
  setupIteratorClass,
} = require('./internal/collections');

// Both classes are radix (compressed) tries over the UTF-16 code units of the
// keys. Nodes are integer ids into typed arrays rather than objects, and an
// edge label is a slice (string, start, length) of one of the key strings, so
// that lookups compare code units with charCodeAt() and never allocate.
//
// The children of a node are kept sorted by the first code unit of their
// label, so a pre-order walk visits the keys in ascending code unit order (a
// key comes before the longer keys that it is a prefix of). A node with few
// children is searched linearly, and one with many by binary search.

// Small enough that the initial typed arrays (Int32Array(16) is 64 bytes) are
// stored on the V8 heap; larger ones need a separate backing store, which is
// much slower to allocate.
const kInitialNodes = 16;
const kInitialSlots = 16;
const kLinearSearchMax = 8;
// A direct table of children can have up to this many entries per child.
const kTableSparseness = 4;
// The fields of a node of a FrozenTrie.
const kLabelStart = 0;
const kLabelLength = 1;
const kChildren = 2;
const kChildCount = 3;
const kNodeFields = 4;
const kFreed = -2;

const kInternal = Symbol('kInternal');

function validateKey(key, name = 'key') {
  if (typeof key !== 'string') {
    throw new ERR_INVALID_ARG_TYPE(name, 'string', key);
  }
}

function growInt32(array, length) {
  const grown = new Int32Array(length);
  TypedArrayPrototypeSet(grown, array);
  return grown;
}

function growUint16(array, length) {
  const grown = new Uint16Array(length);
  TypedArrayPrototypeSet(grown, array);
  return grown;
}

function growUint8(array, length) {
  const grown = new Uint8Array(length);
  TypedArrayPrototypeSet(grown, array);
  return grown;
}

function growArray(array, length) {
  for (let i = array.length; i < length; i++) {
    ArrayPrototypePush(array, undefined);
  }
}

// Returns the index of the code unit ch in chars[start, end), which is
// sorted, or -1. This is kept small so that it is inlined.
function searchChars(chars, start, end, ch) {
  if (end - start > kLinearSearchMax) {
    return binarySearchChars(chars, start, end, ch);
  }
  for (let i = start; i < end; i++) {
    const c = chars[i];
    if (c >= ch) return c === ch ? i : -1;
  }
  return -1;
}

function binarySearchChars(chars, start, end, ch) {
  let lo = start;
  let hi = end - 1;
  while (lo <= hi) {
    const mid = (lo + hi) >>> 1;
    const c = chars[mid];
    if (c < ch) lo = mid + 1;
    else if (c > ch) hi = mid - 1;
    else return mid;
  }
  return -1;
}

// Returns the node of the (code unit, node) pair for ch among the count
// pairs at start in slots, which are sorted by code unit, or -1.
function searchPairs(slots, start, count, ch) {
  if (count > kLinearSearchMax) return binarySearchPairs(slots, start, count, ch);
  for (let i = start, end = start + 2 * count; i < end; i += 2) {
    const c = slots[i];
    if (c >= ch) return c === ch ? slots[i + 1] : -1;
  }
  return -1;
}

function binarySearchPairs(slots, start, count, ch) {
  let lo = 0;
  let hi = count - 1;
  while (lo <= hi) {
    const mid = (lo + hi) >>> 1;
    const c = slots[start + 2 * mid];
    if (c < ch) lo = mid + 1;
    else if (c > ch) hi = mid - 1;
    else return slots[start + 2 * mid + 1];
  }
  return -1;
}

// Returns whether key is a prefix of text. This is faster than
// StringPrototypeStartsWith().
function isPrefix(key, text) {
  return StringPrototypeSlice(text, 0, key.length) === key;
}

// Returns the index of the first code unit >= ch in chars[start, end).
function lowerBound(chars, start, end, ch) {
  let lo = start;
  let hi = end;
  while (lo < hi) {
    const mid = (lo + hi) >>> 1;
    if (chars[mid] < ch) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}

function validateEntry(entry) {
  if (entry === null || (typeof entry !== 'object' &&
                         typeof entry !== 'function')) {
    throw new ERR_INVALID_ARG_TYPE('entry', 'Array', entry);
  }
}

// Formats a trie like util.inspect() formats a Map. iterator yields
// [key, value] pairs.
function inspectTrie(name, size, iterator, depth, options, inspect) {
  if (depth < 0) return options.stylize(`[${name}]`, 'special');
  if (size === 0) return `${name}(0) {}`;
  const opts = {
    ...options,
    depth: options.depth == null ? null : options.depth - 1,
  };
  const max = options.maxArrayLength == null ? 100 : options.maxArrayLength;
  const parts = [];
  for (let i = 0; i < max; i++) {
    const result = iterator.next();
    if (result.done) break;
    const { 0: key, 1: value } = result.value;
    ArrayPrototypePush(parts,
                       `${inspect(key, opts)} => ${inspect(value, opts)}`);
  }
  if (size > max) {
    const more = size - max;
    ArrayPrototypePush(parts, `... ${more} more item${more > 1 ? 's' : ''}`);
  }
  return `${name}(${size}) { ${ArrayPrototypeJoin(parts, ', ')} }`;
}

// Accessors for the private state of Trie, set in its static block.
let trieState;

// Iteration follows the rules for Map iterators, with the keys in ascending
// order instead of insertion order: an iterator is live, so a key that is
// added before the iterator gets past its place in the order is visited, and
// a key that is deleted before it is reached is not. Once an iterator has
// returned done, it stays done.
//
// The iterator remembers the node and the key that it returned last. While
// the shape of the trie is unchanged, it steps to the next node in pre-order,
// which is amortized O(1). When nodes have been split, merged or removed
// since (tracked by a modification counter), it looks up the first key after
// the last one that it returned instead.
class TrieIterator {
  #trie;
  #kind = 0;
  #prefix;
  #node = -1;
  #stop = -1;
  #lastKey = undefined;
  #mod = -1;

  constructor(trie, kind, prefix) {
    this.#trie = trie;
    this.#kind = kind;
    this.#prefix = prefix;
  }

  next() {
    const trie = this.#trie;
    if (trie === undefined) {
      return { value: undefined, done: true };
    }
    const state = trieState;
    let node;
    const mod = state.mod(trie);
    if (this.#mod !== mod) {
      this.#mod = mod;
      const stop = state.prefixNode(trie, this.#prefix);
      this.#stop = stop;
      node = stop < 0 ? -1 :
        state.seek(trie, stop, this.#lastKey, this.#prefix);
    } else {
      node = state.advance(trie, this.#node, this.#stop);
    }
    if (node < 0) {
      this.#trie = undefined;
      this.#lastKey = undefined;
      return { value: undefined, done: true };
    }
    this.#node = node;
    const key = state.key(trie, node);
    this.#lastKey = key;
    let value;
    if (this.#kind === kKeys) {
      value = key;
    } else if (this.#kind === kValues) {
      value = state.value(trie, node);
    } else {
      value = [key, state.value(trie, node)];
    }
    return { value, done: false };
  }
}

setupIteratorClass(TrieIterator, 'Trie Iterator');

/**
 * A mutable radix trie that maps string keys to values. Keys are ordered by
 * their UTF-16 code units, and the trie can find the keys that are prefixes
 * of a string, or that start with a prefix.
 */
class Trie {
  // Per node. Node 0 is the root, which has an empty label.
  #labelStr;
  #labelStart;
  #labelLen;
  // The first code unit of each label, so that finding the next sibling of a
  // node does not have to read its label.
  #firstChars;
  #parent;
  #childStart;
  #childCount;
  #childCap;
  #hasValue;
  #keys;
  #values;
  #nodeTop = 1;
  #freeHead = -1;
  #freeCount = 0;
  // The children of each node: a block of childCap slots at childStart, of
  // which the first childCount are used, sorted by first code unit.
  #slotChars;
  #slotIds;
  #slotTop = 0;
  #slotWaste = 0;
  #size = 0;
  // Changes when nodes are split, merged or removed. See TrieIterator.
  #mod = 0;

  /**
   * @param {Iterable<[string, any]>} [entries]
   */
  constructor(entries) {
    this.#reset();
    if (entries != null) {
      for (const entry of entries) {
        validateEntry(entry);
        this.set(entry[0], entry[1]);
      }
    }
  }

  #reset() {
    this.#labelStr = [''];
    growArray(this.#labelStr, kInitialNodes);
    this.#labelStart = new Int32Array(kInitialNodes);
    this.#labelLen = new Int32Array(kInitialNodes);
    this.#firstChars = new Uint16Array(kInitialNodes);
    this.#parent = new Int32Array(kInitialNodes);
    this.#parent[0] = -1;
    this.#childStart = new Int32Array(kInitialNodes);
    this.#childCount = new Int32Array(kInitialNodes);
    this.#childCap = new Int32Array(kInitialNodes);
    this.#hasValue = new Uint8Array(kInitialNodes);
    this.#keys = allocateArray(kInitialNodes);
    this.#values = allocateArray(kInitialNodes);
    this.#nodeTop = 1;
    this.#freeHead = -1;
    this.#freeCount = 0;
    this.#slotChars = new Uint16Array(kInitialSlots);
    this.#slotIds = new Int32Array(kInitialSlots);
    this.#slotTop = 0;
    this.#slotWaste = 0;
    this.#size = 0;
  }

  /** @type {number} */
  get size() {
    return this.#size;
  }

  #newNode(str, start, len, parent) {
    let node = this.#freeHead;
    if (node >= 0) {
      this.#freeHead = this.#childStart[node];
      this.#freeCount--;
    } else {
      node = this.#nodeTop++;
      if (node === this.#parent.length) this.#growNodes();
    }
    this.#labelStr[node] = str;
    this.#labelStart[node] = start;
    this.#labelLen[node] = len;
    this.#firstChars[node] = StringPrototypeCharCodeAt(str, start);
    this.#parent[node] = parent;
    this.#childStart[node] = 0;
    this.#childCount[node] = 0;
    this.#childCap[node] = 0;
    return node;
  }

  #growNodes() {
    const length = this.#parent.length * 2;
    growArray(this.#labelStr, length);
    this.#labelStart = growInt32(this.#labelStart, length);
    this.#labelLen = growInt32(this.#labelLen, length);
    this.#firstChars = growUint16(this.#firstChars, length);
    this.#parent = growInt32(this.#parent, length);
    this.#childStart = growInt32(this.#childStart, length);
    this.#childCount = growInt32(this.#childCount, length);
    this.#childCap = growInt32(this.#childCap, length);
    this.#hasValue = growUint8(this.#hasValue, length);
    growArray(this.#keys, length);
    growArray(this.#values, length);
  }

  #freeNode(node) {
    this.#slotWaste += this.#childCap[node];
    this.#labelStr[node] = undefined;
    this.#keys[node] = undefined;
    this.#values[node] = undefined;
    this.#hasValue[node] = 0;
    this.#parent[node] = kFreed;
    this.#childCount[node] = 0;
    this.#childCap[node] = 0;
    this.#childStart[node] = this.#freeHead;
    this.#freeHead = node;
    this.#freeCount++;
  }

  // Returns the start of a new block of cap child slots.
  #allocSlots(cap) {
    if (this.#slotTop + cap > this.#slotIds.length) this.#compactSlots(cap);
    const start = this.#slotTop;
    this.#slotTop += cap;
    return start;
  }

  // Copies the blocks in use to new arrays with room for at least as many
  // slots again, plus cap.
  #compactSlots(cap) {
    const live = this.#slotTop - this.#slotWaste;
    let length = this.#slotIds.length;
    while (length < (live + cap) * 2) length *= 2;
    const oldChars = this.#slotChars;
    const oldIds = this.#slotIds;
    const chars = new Uint16Array(length);
    const ids = new Int32Array(length);
    const childStart = this.#childStart;
    const childCap = this.#childCap;
    let top = 0;
    for (let node = 0; node < this.#nodeTop; node++) {
      const nodeCap = childCap[node];
      if (nodeCap === 0) continue;
      const start = childStart[node];
      const count = this.#childCount[node];
      TypedArrayPrototypeSet(
        chars, TypedArrayPrototypeSubarray(oldChars, start, start + count), top);
      TypedArrayPrototypeSet(
        ids, TypedArrayPrototypeSubarray(oldIds, start, start + count), top);
      childStart[node] = top;
      top += nodeCap;
    }
    this.#slotChars = chars;
    this.#slotIds = ids;
    this.#slotTop = top;
    this.#slotWaste = 0;
  }

  #addChild(node, ch, child) {
    const count = this.#childCount[node];
    let start = this.#childStart[node];
    if (count === this.#childCap[node]) {
      const cap = count === 0 ? 2 : count * 2;
      const newStart = this.#allocSlots(cap);
      // #allocSlots() can move the blocks.
      start = this.#childStart[node];
      const chars = this.#slotChars;
      const ids = this.#slotIds;
      for (let i = 0; i < count; i++) {
        chars[newStart + i] = chars[start + i];
        ids[newStart + i] = ids[start + i];
      }
      this.#slotWaste += this.#childCap[node];
      this.#childStart[node] = newStart;
      this.#childCap[node] = cap;
      start = newStart;
    }
    const chars = this.#slotChars;
    const ids = this.#slotIds;
    const end = start + count;
    let i = end;
    if (count > kLinearSearchMax) {
      // A node can have up to 65,536 children, which are moved by copyWithin()
      // rather than one at a time.
      let hi = end;
      i = start;
      while (i < hi) {
        const mid = (i + hi) >>> 1;
        if (chars[mid] < ch) i = mid + 1;
        else hi = mid;
      }
      TypedArrayPrototypeCopyWithin(chars, i + 1, i, end);
      TypedArrayPrototypeCopyWithin(ids, i + 1, i, end);
    } else {
      while (i > start && chars[i - 1] > ch) {
        chars[i] = chars[i - 1];
        ids[i] = ids[i - 1];
        i--;
      }
    }
    chars[i] = ch;
    ids[i] = child;
    this.#childCount[node] = count + 1;
  }

  #removeChild(node, ch) {
    const start = this.#childStart[node];
    const end = start + this.#childCount[node];
    const chars = this.#slotChars;
    const ids = this.#slotIds;
    const i = searchChars(chars, start, end, ch);
    if (end - i > kLinearSearchMax) {
      TypedArrayPrototypeCopyWithin(chars, i, i + 1, end);
      TypedArrayPrototypeCopyWithin(ids, i, i + 1, end);
    } else {
      for (let k = i + 1; k < end; k++) {
        chars[k - 1] = chars[k];
        ids[k - 1] = ids[k];
      }
    }
    this.#childCount[node]--;
  }

  // Returns the slot of the child of node whose label starts with ch, or -1.
  #childSlot(node, ch) {
    const start = this.#childStart[node];
    return searchChars(this.#slotChars, start,
                       start + this.#childCount[node], ch);
  }

  // Returns the node that holds key, or -1. Like a PATRICIA trie, this only
  // looks at the first code unit of each edge, and then compares the key
  // that the node holds with key, which is much faster than comparing the
  // labels one code unit at a time.
  #find(key) {
    const len = key.length;
    const labelLen = this.#labelLen;
    const childStart = this.#childStart;
    const childCount = this.#childCount;
    const chars = this.#slotChars;
    const ids = this.#slotIds;
    let node = 0;
    let depth = 0;
    while (depth < len) {
      const start = childStart[node];
      const slot = searchChars(chars, start, start + childCount[node],
                               StringPrototypeCharCodeAt(key, depth));
      if (slot < 0) return -1;
      node = ids[slot];
      depth += labelLen[node];
    }
    return depth === len && this.#hasValue[node] === 1 &&
      this.#keys[node] === key ? node : -1;
  }

  // Returns the topmost node whose path starts with prefix, so that its
  // subtree holds exactly the keys that start with prefix, or -1 when there
  // is none.
  #prefixNode(prefix) {
    const len = prefix.length;
    let node = 0;
    let depth = 0;
    while (depth < len) {
      const slot = this.#childSlot(node,
                                   StringPrototypeCharCodeAt(prefix, depth));
      if (slot < 0) return -1;
      node = this.#slotIds[slot];
      const str = this.#labelStr[node];
      const offset = this.#labelStart[node] - depth;
      const end = depth + this.#labelLen[node];
      for (let i = depth + 1; i < end; i++) {
        if (i === len) return node;
        if (StringPrototypeCharCodeAt(str, offset + i) !==
            StringPrototypeCharCodeAt(prefix, i)) {
          return -1;
        }
      }
      depth = end;
    }
    return node;
  }

  // Returns the first node in pre-order, starting at node, that holds a
  // value, or -1.
  #firstValue(node) {
    while (this.#hasValue[node] === 0) {
      if (this.#childCount[node] === 0) return -1;
      node = this.#slotIds[this.#childStart[node]];
    }
    return node;
  }

  // Returns the first node after the subtree of node in pre-order that holds
  // a value and is in the subtree of stop, or -1.
  #nextAfter(node, stop) {
    const ids = this.#slotIds;
    while (node !== stop && node !== 0) {
      const parent = this.#parent[node];
      const slot = this.#childSlot(parent, this.#firstChars[node]) + 1;
      if (slot < this.#childStart[parent] + this.#childCount[parent]) {
        return this.#firstValue(ids[slot]);
      }
      node = parent;
    }
    return -1;
  }

  // Returns the next node after node in pre-order that holds a value and is
  // in the subtree of stop, or -1.
  #advance(node, stop) {
    if (this.#childCount[node] > 0) {
      return this.#firstValue(this.#slotIds[this.#childStart[node]]);
    }
    return this.#nextAfter(node, stop);
  }

  // Returns the node that holds the smallest key greater than key, or -1.
  #successor(key) {
    const len = key.length;
    let node = 0;
    let depth = 0;
    for (;;) {
      const start = this.#childStart[node];
      const count = this.#childCount[node];
      if (depth === len) {
        if (count > 0) return this.#firstValue(this.#slotIds[start]);
        return this.#nextAfter(node, 0);
      }
      const ch = StringPrototypeCharCodeAt(key, depth);
      const slot = lowerBound(this.#slotChars, start, start + count, ch);
      if (slot === start + count) return this.#nextAfter(node, 0);
      const child = this.#slotIds[slot];
      if (this.#slotChars[slot] !== ch) return this.#firstValue(child);
      const str = this.#labelStr[child];
      const offset = this.#labelStart[child] - depth;
      const end = depth + this.#labelLen[child];
      for (let i = depth + 1; i < end; i++) {
        // The key ends inside the label, so every key below child is
        // greater.
        if (i === len) return this.#firstValue(child);
        const a = StringPrototypeCharCodeAt(str, offset + i);
        const b = StringPrototypeCharCodeAt(key, i);
        if (a !== b) {
          return a > b ? this.#firstValue(child) : this.#nextAfter(child, 0);
        }
      }
      node = child;
      depth = end;
    }
  }

  // Returns the node that holds the longest key that is a prefix of text, or
  // -1.
  #longestPrefix(text) {
    // First follow only the first code unit of each edge, as #find() does.
    // If the deepest key found on the way is a prefix of text, the walk did
    // not leave the path of text before it, and it is the answer. Otherwise
    // compare the labels.
    const len = text.length;
    const labelLen = this.#labelLen;
    const hasValue = this.#hasValue;
    let node = 0;
    let depth = 0;
    let best = hasValue[0] === 1 ? 0 : -1;
    while (depth < len) {
      const slot = this.#childSlot(node, StringPrototypeCharCodeAt(text, depth));
      if (slot < 0) break;
      node = this.#slotIds[slot];
      depth += labelLen[node];
      if (depth > len) break;
      if (hasValue[node] === 1) best = node;
    }
    if (best <= 0 || isPrefix(this.#keys[best], text)) {
      return best;
    }
    return this.#longestPrefixExact(text);
  }

  #longestPrefixExact(text) {
    const len = text.length;
    let node = 0;
    let depth = 0;
    let best = this.#hasValue[0] === 1 ? 0 : -1;
    while (depth < len) {
      const slot = this.#childSlot(node, StringPrototypeCharCodeAt(text, depth));
      if (slot < 0) break;
      const child = this.#slotIds[slot];
      const l = this.#labelLen[child];
      if (depth + l > len) break;
      const str = this.#labelStr[child];
      const offset = this.#labelStart[child] - depth;
      let i = depth + 1;
      const end = depth + l;
      while (i < end && StringPrototypeCharCodeAt(str, offset + i) ===
                        StringPrototypeCharCodeAt(text, i)) {
        i++;
      }
      if (i < end) break;
      node = child;
      depth = end;
      if (this.#hasValue[node] === 1) best = node;
    }
    return best;
  }

  /**
   * @param {string} key
   * @returns {any} The value, or undefined when the trie has no such key.
   */
  get(key) {
    validateKey(key);
    const node = this.#find(key);
    return node < 0 ? undefined : this.#values[node];
  }

  /**
   * @param {string} key
   * @returns {boolean}
   */
  has(key) {
    validateKey(key);
    return this.#find(key) >= 0;
  }

  /**
   * Sets the value for a key.
   * @param {string} key
   * @param {any} value
   * @returns {Trie} The trie.
   */
  set(key, value) {
    validateKey(key);
    const len = key.length;
    let node = 0;
    let depth = 0;
    for (;;) {
      if (depth === len) {
        if (this.#hasValue[node] === 0) {
          this.#hasValue[node] = 1;
          this.#keys[node] = key;
          this.#size++;
        }
        this.#values[node] = value;
        return this;
      }
      const ch = StringPrototypeCharCodeAt(key, depth);
      const slot = this.#childSlot(node, ch);
      if (slot < 0) {
        const leaf = this.#newNode(key, depth, len - depth, node);
        this.#hasValue[leaf] = 1;
        this.#keys[leaf] = key;
        this.#values[leaf] = value;
        this.#addChild(node, ch, leaf);
        this.#size++;
        return this;
      }
      const child = this.#slotIds[slot];
      const str = this.#labelStr[child];
      const labelStart = this.#labelStart[child];
      const l = this.#labelLen[child];
      const offset = labelStart - depth;
      let i = depth + 1;
      const end = depth + l;
      while (i < end && i < len &&
             StringPrototypeCharCodeAt(str, offset + i) ===
             StringPrototypeCharCodeAt(key, i)) {
        i++;
      }
      if (i === end) {
        node = child;
        depth = end;
        continue;
      }
      // Split the edge to child after m code units.
      const m = i - depth;
      this.#mod++;
      const mid = this.#newNode(str, labelStart, m, node);
      // #newNode() can grow the arrays, but does not move the slots.
      this.#slotIds[slot] = mid;
      this.#labelStart[child] = labelStart + m;
      this.#labelLen[child] = l - m;
      const childChar = StringPrototypeCharCodeAt(str, labelStart + m);
      this.#firstChars[child] = childChar;
      this.#parent[child] = mid;
      this.#addChild(mid, childChar, child);
      if (i === len) {
        this.#hasValue[mid] = 1;
        this.#keys[mid] = key;
        this.#values[mid] = value;
      } else {
        const leaf = this.#newNode(key, i, len - i, mid);
        this.#hasValue[leaf] = 1;
        this.#keys[leaf] = key;
        this.#values[leaf] = value;
        this.#addChild(mid, StringPrototypeCharCodeAt(key, i), leaf);
      }
      this.#size++;
      return this;
    }
  }

  // Replaces node, which has no value and one child, with that child.
  #merge(node) {
    const child = this.#slotIds[this.#childStart[node]];
    const parent = this.#parent[node];
    const l = this.#labelLen[node];
    // The label string of child is a key that passes through node, so the
    // label of node comes just before the label of child in it.
    this.#labelStart[child] -= l;
    this.#labelLen[child] += l;
    this.#parent[child] = parent;
    const ch = this.#firstChars[node];
    this.#firstChars[child] = ch;
    this.#slotIds[this.#childSlot(parent, ch)] = child;
    this.#freeNode(node);
  }

  /**
   * Removes a key.
   * @param {string} key
   * @returns {boolean} Whether the trie had the key.
   */
  delete(key) {
    validateKey(key);
    const node = this.#find(key);
    if (node < 0) return false;
    this.#hasValue[node] = 0;
    this.#keys[node] = undefined;
    this.#values[node] = undefined;
    this.#size--;
    this.#mod++;
    if (node === 0) return true;
    const count = this.#childCount[node];
    if (count === 1) {
      this.#merge(node);
    } else if (count === 0) {
      const parent = this.#parent[node];
      this.#removeChild(parent, this.#firstChars[node]);
      this.#freeNode(node);
      if (parent !== 0 && this.#hasValue[parent] === 0 &&
          this.#childCount[parent] === 1) {
        this.#merge(parent);
      }
    }
    return true;
  }

  /** Removes all keys. */
  clear() {
    this.#reset();
    this.#mod++;
  }

  /**
   * Returns the longest key that is a prefix of text.
   * @param {string} text
   * @returns {string|undefined}
   */
  longestPrefixOf(text) {
    validateKey(text, 'text');
    const node = this.#longestPrefix(text);
    return node < 0 ? undefined : this.#keys[node];
  }

  /**
   * Returns the longest key that is a prefix of text, and its value.
   * @param {string} text
   * @returns {[string, any]|undefined}
   */
  longestPrefixEntry(text) {
    validateKey(text, 'text');
    const node = this.#longestPrefix(text);
    return node < 0 ? undefined : [this.#keys[node], this.#values[node]];
  }

  /**
   * Returns whether any key starts with prefix.
   * @param {string} prefix
   * @returns {boolean}
   */
  hasPrefix(prefix) {
    validateKey(prefix, 'prefix');
    if (prefix.length === 0) return this.#size > 0;
    return this.#prefixNode(prefix) >= 0;
  }

  /**
   * @param {string} prefix
   * @returns {Iterator<string>} The keys that start with prefix, in order.
   */
  keysWithPrefix(prefix) {
    validateKey(prefix, 'prefix');
    return new TrieIterator(this, kKeys, prefix);
  }

  /**
   * @param {string} prefix
   * @returns {Iterator<any>} The values of the keys that start with prefix.
   */
  valuesWithPrefix(prefix) {
    validateKey(prefix, 'prefix');
    return new TrieIterator(this, kValues, prefix);
  }

  /**
   * @param {string} prefix
   * @returns {Iterator<[string, any]>} The entries whose keys start with
   *   prefix.
   */
  entriesWithPrefix(prefix) {
    validateKey(prefix, 'prefix');
    return new TrieIterator(this, kEntries, prefix);
  }

  /**
   * Calls callback(value, key, trie) for each key, in order.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    let mod = this.#mod;
    let node = this.#firstValue(0);
    while (node >= 0) {
      const key = this.#keys[node];
      FunctionPrototypeCall(callback, thisArg, this.#values[node], key, this);
      if (this.#mod === mod) {
        node = this.#advance(node, 0);
      } else {
        mod = this.#mod;
        node = this.#successor(key);
      }
    }
  }

  /** @returns {Iterator<string>} The keys, in order. */
  keys() {
    return new TrieIterator(this, kKeys, '');
  }

  /** @returns {Iterator<any>} The values, in the order of their keys. */
  values() {
    return new TrieIterator(this, kValues, '');
  }

  /** @returns {Iterator<[string, any]>} The entries, in order. */
  entries() {
    return new TrieIterator(this, kEntries, '');
  }

  /**
   * Returns an immutable copy of the trie, which is more compact and faster
   * to search.
   * @returns {FrozenTrie}
   */
  freeze() {
    // Number the nodes in pre-order, so that the keys of a subtree are
    // contiguous and in order.
    const nodes = this.#nodeTop - this.#freeCount;
    const labels = [];
    const labelOffsets = new Int32Array(nodes + 1);
    const childOffsets = new Int32Array(nodes + 1);
    const chars = new Uint16Array(nodes - 1);
    const ids = new Int32Array(nodes - 1);
    const valueBegin = new Int32Array(nodes + 1);
    const valueEnd = new Int32Array(nodes);
    const keys = [];
    const values = allocateArray(this.#size);
    // A stack of (node, slot in ids that refers to it).
    const stack = [0, -1];
    let id = 0;
    let labelOffset = 0;
    let childOffset = 0;
    while (stack.length > 0) {
      const slot = ArrayPrototypePop(stack);
      const node = ArrayPrototypePop(stack);
      if (slot >= 0) ids[slot] = id;
      const l = this.#labelLen[node];
      if (l > 0) {
        const start = this.#labelStart[node];
        ArrayPrototypePush(labels,
                           StringPrototypeSlice(this.#labelStr[node],
                                                start, start + l));
      }
      labelOffsets[id] = labelOffset;
      labelOffset += l;
      valueBegin[id] = keys.length;
      if (this.#hasValue[node] === 1) {
        values[keys.length] = this.#values[node];
        ArrayPrototypePush(keys, this.#keys[node]);
      }
      childOffsets[id] = childOffset;
      const start = this.#childStart[node];
      const count = this.#childCount[node];
      for (let i = count - 1; i >= 0; i--) {
        chars[childOffset + i] = this.#slotChars[start + i];
        ArrayPrototypePush(stack, this.#slotIds[start + i], childOffset + i);
      }
      childOffset += count;
      id++;
    }
    labelOffsets[nodes] = labelOffset;
    childOffsets[nodes] = childOffset;
    valueBegin[nodes] = keys.length;
    // The children of a node come after it, so a reverse pass sees them
    // first.
    for (let node = nodes - 1; node >= 0; node--) {
      const end = childOffsets[node + 1];
      valueEnd[node] = end > childOffsets[node] ?
        valueEnd[ids[end - 1]] : valueBegin[node + 1];
    }
    // Pack the nodes into records of kNodeFields integers, and their
    // children into (code unit, node) pairs, for locality. Nodes with many
    // children whose code units are close enough together get a direct
    // table instead: the minimum code unit, the number of entries, and then
    // a node or -1 per entry.
    const records = new Int32Array(nodes * kNodeFields);
    let slotsLength = 2 * (nodes - 1);
    for (let node = 0; node < nodes; node++) {
      const begin = childOffsets[node];
      const count = childOffsets[node + 1] - begin;
      const record = node * kNodeFields;
      records[record + kLabelStart] = labelOffsets[node];
      records[record + kLabelLength] =
        labelOffsets[node + 1] - labelOffsets[node];
      const span = count > kLinearSearchMax ?
        chars[begin + count - 1] - chars[begin] + 1 : 0;
      if (span > 0 && span <= count * kTableSparseness) {
        records[record + kChildren] = slotsLength;
        records[record + kChildCount] = -1;
        slotsLength += 2 + span;
      } else {
        records[record + kChildren] = 2 * begin;
        records[record + kChildCount] = count;
      }
    }
    const slots = new Int32Array(slotsLength);
    for (let i = 0; i < nodes - 1; i++) {
      slots[2 * i] = chars[i];
      slots[2 * i + 1] = ids[i];
    }
    for (let node = 0; node < nodes; node++) {
      const record = node * kNodeFields;
      if (records[record + kChildCount] >= 0) continue;
      const table = records[record + kChildren];
      const begin = childOffsets[node];
      const end = childOffsets[node + 1];
      const min = chars[begin];
      const span = chars[end - 1] - min + 1;
      slots[table] = min;
      slots[table + 1] = span;
      TypedArrayPrototypeFill(slots, -1, table + 2, table + 2 + span);
      for (let i = begin; i < end; i++) slots[table + 2 + chars[i] - min] = ids[i];
    }
    return createFrozenTrie(ArrayPrototypeJoin(labels, ''), records, slots,
                            valueBegin, valueEnd, keys, values);
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectTrie('Trie', this.#size, this.entries(), depth, options,
                       inspect);
  }

  static {
    // Not __proto__: null, which would put the object in dictionary mode,
    // where V8 cannot inline the accessors.
    trieState = {
      mod: (trie) => trie.#mod,
      key: (trie, node) => trie.#keys[node],
      value: (trie, node) => trie.#values[node],
      prefixNode: (trie, prefix) => trie.#prefixNode(prefix),
      advance: (trie, node, stop) => trie.#advance(node, stop),
      seek(trie, stop, lastKey, prefix) {
        if (lastKey === undefined) return trie.#firstValue(stop);
        const node = trie.#successor(lastKey);
        if (node < 0 || !StringPrototypeStartsWith(trie.#keys[node], prefix)) {
          return -1;
        }
        return node;
      },
    };
  }
}

defineMethodAlias(Trie, SymbolIterator, 'entries');
setToStringTag(Trie, 'Trie');

// Set in the static block of FrozenTrie.
let createFrozenTrie;

class FrozenTrieIterator {
  #keys;
  #values;
  #kind = 0;
  #index = 0;
  #end = 0;

  constructor(keys, values, kind, begin, end) {
    this.#keys = keys;
    this.#values = values;
    this.#kind = kind;
    this.#index = begin;
    this.#end = end;
  }

  next() {
    const index = this.#index;
    if (index >= this.#end) {
      this.#keys = undefined;
      this.#values = undefined;
      return { value: undefined, done: true };
    }
    this.#index = index + 1;
    let value;
    if (this.#kind === kKeys) {
      value = this.#keys[index];
    } else if (this.#kind === kValues) {
      value = this.#values[index];
    } else {
      value = [this.#keys[index], this.#values[index]];
    }
    return { value, done: false };
  }
}

setupIteratorClass(FrozenTrieIterator, 'FrozenTrie Iterator');

/**
 * An immutable radix trie, created by trie.freeze() or FrozenTrie.from().
 * Its nodes are numbered in pre-order and its edge labels are concatenated
 * into one string, so it is compact, and the keys that start with a prefix
 * are a contiguous range.
 */
class FrozenTrie {
  // All edge labels, concatenated in pre-order.
  #labels;
  // kNodeFields integers per node: the start and length of its label in
  // #labels, and where its children are in #slots and how many there are.
  // The children are (code unit, node) pairs sorted by code unit, or, when
  // the count is -1, a direct table. See Trie.prototype.freeze().
  #nodes;
  #slots;
  // The keys in the subtree of node n are #keys[#valueBegin[n],
  // #valueEnd[n]). Node n holds a value when
  // #valueBegin[n + 1] > #valueBegin[n].
  #valueBegin;
  #valueEnd;
  #keys;
  #values;

  /**
   * @param {Iterable<[string, any]>} [entries]
   */
  constructor(entries) {
    if (entries === kInternal) return;
    const frozen = new Trie(entries).freeze();
    this.#labels = frozen.#labels;
    this.#nodes = frozen.#nodes;
    this.#slots = frozen.#slots;
    this.#valueBegin = frozen.#valueBegin;
    this.#valueEnd = frozen.#valueEnd;
    this.#keys = frozen.#keys;
    this.#values = frozen.#values;
  }

  /**
   * Creates a FrozenTrie from [key, value] entries. When a key appears more
   * than once, the last value is kept.
   * @param {Iterable<[string, any]>} entries
   * @returns {FrozenTrie}
   */
  static from(entries) {
    return new Trie(entries).freeze();
  }

  /** @type {number} */
  get size() {
    return this.#keys.length;
  }

  // Returns the child of node whose label starts with ch, or -1.
  #child(node, ch) {
    const record = node * kNodeFields;
    const slots = this.#slots;
    const start = this.#nodes[record + kChildren];
    const count = this.#nodes[record + kChildCount];
    if (count < 0) {
      const index = ch - slots[start];
      if (index < 0 || index >= slots[start + 1]) return -1;
      return slots[start + 2 + index];
    }
    return searchPairs(slots, start, count, ch);
  }

  // Returns the index of key, or -1. See Trie.#find().
  #indexOf(key) {
    const len = key.length;
    const nodes = this.#nodes;
    let node = 0;
    let depth = 0;
    while (depth < len) {
      node = this.#child(node, StringPrototypeCharCodeAt(key, depth));
      if (node < 0) return -1;
      depth += nodes[node * kNodeFields + kLabelLength];
    }
    if (depth !== len) return -1;
    const index = this.#valueBegin[node];
    return this.#valueBegin[node + 1] > index && this.#keys[index] === key ?
      index : -1;
  }

  // See Trie.#prefixNode().
  #prefixNode(prefix) {
    const len = prefix.length;
    const labels = this.#labels;
    let node = 0;
    let depth = 0;
    while (depth < len) {
      node = this.#child(node, StringPrototypeCharCodeAt(prefix, depth));
      if (node < 0) return -1;
      const record = node * kNodeFields;
      const start = this.#nodes[record + kLabelStart];
      const end = depth + this.#nodes[record + kLabelLength];
      const offset = start - depth;
      for (let i = depth + 1; i < end; i++) {
        if (i === len) return node;
        if (StringPrototypeCharCodeAt(labels, offset + i) !==
            StringPrototypeCharCodeAt(prefix, i)) {
          return -1;
        }
      }
      depth = end;
    }
    return node;
  }

  // Returns the index of the longest key that is a prefix of text, or -1.
  #longestPrefix(text) {
    // See Trie.#longestPrefix().
    const len = text.length;
    const nodes = this.#nodes;
    const valueBegin = this.#valueBegin;
    let node = 0;
    let depth = 0;
    let best = valueBegin[1] > 0 ? 0 : -1;
    while (depth < len) {
      node = this.#child(node, StringPrototypeCharCodeAt(text, depth));
      if (node < 0) break;
      depth += nodes[node * kNodeFields + kLabelLength];
      if (depth > len) break;
      const index = valueBegin[node];
      if (valueBegin[node + 1] > index) best = index;
    }
    if (best < 0 || isPrefix(this.#keys[best], text)) {
      return best;
    }
    return this.#longestPrefixExact(text);
  }

  #longestPrefixExact(text) {
    const len = text.length;
    const labels = this.#labels;
    const valueBegin = this.#valueBegin;
    let node = 0;
    let depth = 0;
    let best = valueBegin[1] > 0 ? 0 : -1;
    while (depth < len) {
      const child = this.#child(node, StringPrototypeCharCodeAt(text, depth));
      if (child < 0) break;
      node = child;
      const record = node * kNodeFields;
      const start = this.#nodes[record + kLabelStart];
      const end = depth + this.#nodes[record + kLabelLength];
      if (end > len) break;
      const offset = start - depth;
      let i = depth + 1;
      while (i < end && StringPrototypeCharCodeAt(labels, offset + i) ===
                        StringPrototypeCharCodeAt(text, i)) {
        i++;
      }
      if (i < end) break;
      depth = end;
      const index = valueBegin[node];
      if (valueBegin[node + 1] > index) best = index;
    }
    return best;
  }

  /**
   * @param {string} key
   * @returns {any} The value, or undefined when the trie has no such key.
   */
  get(key) {
    validateKey(key);
    const index = this.#indexOf(key);
    return index < 0 ? undefined : this.#values[index];
  }

  /**
   * @param {string} key
   * @returns {boolean}
   */
  has(key) {
    validateKey(key);
    return this.#indexOf(key) >= 0;
  }

  /**
   * @param {string} text
   * @returns {string|undefined} The longest key that is a prefix of text.
   */
  longestPrefixOf(text) {
    validateKey(text, 'text');
    const index = this.#longestPrefix(text);
    return index < 0 ? undefined : this.#keys[index];
  }

  /**
   * @param {string} text
   * @returns {[string, any]|undefined} The longest key that is a prefix of
   *   text, and its value.
   */
  longestPrefixEntry(text) {
    validateKey(text, 'text');
    const index = this.#longestPrefix(text);
    return index < 0 ? undefined : [this.#keys[index], this.#values[index]];
  }

  /**
   * @param {string} prefix
   * @returns {boolean} Whether any key starts with prefix.
   */
  hasPrefix(prefix) {
    validateKey(prefix, 'prefix');
    const node = this.#prefixNode(prefix);
    return node >= 0 && this.#valueEnd[node] > this.#valueBegin[node];
  }

  #withPrefix(prefix, kind) {
    validateKey(prefix, 'prefix');
    const node = this.#prefixNode(prefix);
    const begin = node < 0 ? 0 : this.#valueBegin[node];
    const end = node < 0 ? 0 : this.#valueEnd[node];
    return new FrozenTrieIterator(this.#keys, this.#values, kind, begin, end);
  }

  /**
   * @param {string} prefix
   * @returns {Iterator<string>} The keys that start with prefix, in order.
   */
  keysWithPrefix(prefix) {
    return this.#withPrefix(prefix, kKeys);
  }

  /**
   * @param {string} prefix
   * @returns {Iterator<any>} The values of the keys that start with prefix.
   */
  valuesWithPrefix(prefix) {
    return this.#withPrefix(prefix, kValues);
  }

  /**
   * @param {string} prefix
   * @returns {Iterator<[string, any]>} The entries whose keys start with
   *   prefix.
   */
  entriesWithPrefix(prefix) {
    return this.#withPrefix(prefix, kEntries);
  }

  /**
   * Calls callback(value, key, trie) for each key, in order.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    const keys = this.#keys;
    const values = this.#values;
    for (let i = 0; i < keys.length; i++) {
      FunctionPrototypeCall(callback, thisArg, values[i], keys[i], this);
    }
  }

  /** @returns {Iterator<string>} The keys, in order. */
  keys() {
    return new FrozenTrieIterator(this.#keys, this.#values, kKeys, 0,
                                  this.#keys.length);
  }

  /** @returns {Iterator<any>} The values, in the order of their keys. */
  values() {
    return new FrozenTrieIterator(this.#keys, this.#values, kValues, 0,
                                  this.#keys.length);
  }

  /** @returns {Iterator<[string, any]>} The entries, in order. */
  entries() {
    return new FrozenTrieIterator(this.#keys, this.#values, kEntries, 0,
                                  this.#keys.length);
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectTrie('FrozenTrie', this.#keys.length, this.entries(), depth,
                       options, inspect);
  }

  static {
    createFrozenTrie = (labels, nodes, slots, valueBegin, valueEnd, keys,
                        values) => {
      const frozen = new FrozenTrie(kInternal);
      frozen.#labels = labels;
      frozen.#nodes = nodes;
      frozen.#slots = slots;
      frozen.#valueBegin = valueBegin;
      frozen.#valueEnd = valueEnd;
      frozen.#keys = keys;
      frozen.#values = values;
      return frozen;
    };
  }
}

defineMethodAlias(FrozenTrie, SymbolIterator, 'entries');
setToStringTag(FrozenTrie, 'FrozenTrie');

// PatternTrie is a radix trie of patterns, made of objects rather than typed
// arrays because its nodes have more kinds of children. The edge into a
// literal node is labelled with a run of literal code units (which can include
// separators). Any node can also have parameter children, which each match the
// rest of a segment, and a tail child, which matches the rest of the path.
// Patterns are parsed into tokens: literal strings, parameter tokens and tail
// tokens, by a built-in syntax or by a function that the trie is given.

const kPathSyntax = 0;
const kMqttSyntax = 1;
const kCustomSyntax = 2;

const kNoFolding = 0;
const kAsciiFolding = 1;

// The kinds of tokens of a parsed pattern, other than literal strings.
const kParam = 1;
const kTail = 2;

// The largest maxLength of a parameter, which stands for no limit. It is a
// small integer on every platform, and longer than any string.
const kUnbounded = 2 ** 30 - 1;

// The capture start of a tail that matched no segments.
const kNoCapture = -1;
// The capture start of a capture group of a parameter pattern, whose text is
// in captureValues.
const kGroupCapture = -2;

class PatternNode {
  constructor(label, parent) {
    this.label = label;
    this.parent = parent;
    // The first code units of the labels of the literal children, sorted,
    // and the children in the same order.
    this.chars = [];
    this.kids = [];
    // The first parameter child, or null. The parameter children are a list,
    // in the order in which they are tried, linked by nextParam: a direct
    // field rather than an array, because a lookup that passes a parameter
    // would otherwise load one more object, often not in the cache.
    this.param = null;
    this.nextParam = null;
    this.tail = null;
    // The entry of the pattern that ends here.
    this.entry = null;
    // The entry of a pattern whose tail, with a minSegments of 0, also
    // matches when the path ends before the separator in front of the tail,
    // here. In MQTT syntax, 'a/#' also matches 'a'.
    this.zeroTail = null;
    // For a parameter node, what it matches: a parameter spec, shared by all
    // the parameter nodes of a trie that match alike (see #specs), and null
    // for other nodes. Keeping these fields out of the nodes makes the nodes
    // smaller, which makes lookups in large tries faster.
    this.spec = null;
  }
}

// Returns the index of ch in the sorted array chars, or -1.
function findChar(chars, ch) {
  const n = chars.length;
  if (n <= kLinearSearchMax) {
    for (let i = 0; i < n; i++) {
      const c = chars[i];
      if (c === ch) return i;
      if (c > ch) return -1;
    }
    return -1;
  }
  let lo = 0;
  let hi = n - 1;
  while (lo <= hi) {
    const mid = (lo + hi) >>> 1;
    const c = chars[mid];
    if (c === ch) return mid;
    if (c < ch) lo = mid + 1; else hi = mid - 1;
  }
  return -1;
}

function addChild(node, ch, child) {
  const chars = node.chars;
  let i = chars.length;
  while (i > 0 && chars[i - 1] > ch) i--;
  ArrayPrototypeSplice(chars, i, 0, ch);
  ArrayPrototypeSplice(node.kids, i, 0, child);
}

// Returns the node at the end of text, starting from node, and adds and splits
// nodes as needed.
function insertLiteral(node, text) {
  let i = 0;
  const length = text.length;
  while (i < length) {
    const ch = StringPrototypeCharCodeAt(text, i);
    const index = findChar(node.chars, ch);
    if (index < 0) {
      const child = new PatternNode(StringPrototypeSlice(text, i), node);
      addChild(node, ch, child);
      return child;
    }
    const child = node.kids[index];
    const label = child.label;
    const max = label.length < length - i ? label.length : length - i;
    let j = 1;
    while (j < max &&
           StringPrototypeCharCodeAt(label, j) ===
           StringPrototypeCharCodeAt(text, i + j)) {
      j++;
    }
    if (j === label.length) {
      node = child;
      i += j;
      continue;
    }
    // Split the edge: the first j code units go to a new node in between.
    const middle = new PatternNode(StringPrototypeSlice(label, 0, j), node);
    child.label = StringPrototypeSlice(label, j);
    child.parent = middle;
    node.kids[index] = middle;
    addChild(middle, StringPrototypeCharCodeAt(child.label, 0), child);
    node = middle;
    i += j;
  }
  return node;
}

// Returns text with the ASCII letters A to Z in lower case.
function foldAscii(text) {
  let folded = '';
  let start = 0;
  for (let i = 0; i < text.length; i++) {
    const c = StringPrototypeCharCodeAt(text, i);
    if (c >= 0x41 && c <= 0x5a) {
      folded += StringPrototypeSlice(text, start, i) +
                StringFromCharCode(c | 0x20);
      start = i + 1;
    }
  }
  return start === 0 ? text : folded + StringPrototypeSlice(text, start);
}

// Returns the literal child of node whose label matches path at pos, or null.
function literalChild(node, path, pos) {
  const index = findChar(node.chars, StringPrototypeCharCodeAt(path, pos));
  if (index < 0) return null;
  const child = node.kids[index];
  const label = child.label;
  const length = label.length;
  if (pos + length > path.length) return null;
  for (let j = 1; j < length; j++) {
    if (StringPrototypeCharCodeAt(label, j) !==
        StringPrototypeCharCodeAt(path, pos + j)) {
      return null;
    }
  }
  return child;
}

// The captures of the last match, in the order of the wildcards in the
// pattern: the start and end of the text of each, or kNoCapture, or
// kGroupCapture with the text in captureValues.
//
// Matching only runs code other than this module's in select functions, and
// those run at the end of a path, before any captures of the match are
// written: the captures are written as the recursion unwinds after the last
// select function has accepted an entry. So one set of arrays serves every
// PatternTrie, even when a select function matches paths itself.
let captureStarts = new Int32Array(kInitialSlots);
let captureEnds = new Int32Array(kInitialSlots);
let captureValues = allocateArray(kInitialSlots);
// The result of the select function that accepted the last match.
let selected;

function reserveCaptures(count) {
  if (count > captureStarts.length) {
    let length = captureStarts.length;
    while (length < count) length *= 2;
    captureStarts = new Int32Array(length);
    captureEnds = new Int32Array(length);
    captureValues = allocateArray(length);
  }
}

// Returns the text of capture i of the last match.
function captureText(path, i) {
  const start = captureStarts[i];
  if (start >= 0) return StringPrototypeSlice(path, start, captureEnds[i]);
  if (start === kNoCapture) return undefined;
  const text = captureValues[i];
  captureValues[i] = undefined;
  return text;
}

// Drops the references to the captured text of the last match.
function releaseCaptures(count) {
  for (let i = 0; i < count; i++) {
    if (captureStarts[i] === kGroupCapture) captureValues[i] = undefined;
  }
}

// Returns entry if there is no select function or it accepts the value of
// entry, and null otherwise.
function accept(entry, select) {
  if (select === undefined) return entry;
  const result = select(entry.value, entry.pattern);
  if (result === undefined) return null;
  selected = result;
  return entry;
}

// Returns the entry of the pattern that ends at node, or whose tail matches no
// segments there, or null.
function matchEnd(node, cap, select) {
  if (select === undefined) {
    if (node.entry !== null) return node.entry;
    if (node.zeroTail !== null) captureStarts[cap] = kNoCapture;
    return node.zeroTail;
  }
  if (node.entry !== null) {
    const entry = accept(node.entry, select);
    if (entry !== null) return entry;
  }
  if (node.zeroTail !== null) {
    const entry = accept(node.zeroTail, select);
    if (entry !== null) captureStarts[cap] = kNoCapture;
    return entry;
  }
  return null;
}

// The result of testParam() for a parameter without capture groups.
const kWholeMatch = [];

// Returns null if a parameter with spec does not match the text of source
// from pos to end, and otherwise the result of its pattern if it captures
// groups, or kWholeMatch.
function testParam(spec, source, pos, end) {
  const pattern = spec.pattern;
  const groups = spec.groups;
  if (groups === 0) {
    const length = end - pos;
    if (length < spec.minLength || length > spec.maxLength) return null;
    if (pattern !== null &&
        RegExpPrototypeExec(pattern, StringPrototypeSlice(source, pos, end)) ===
        null) {
      return null;
    }
    return kWholeMatch;
  }
  const match = RegExpPrototypeExec(pattern,
                                    StringPrototypeSlice(source, pos, end));
  if (match === null) return null;
  for (let g = 1; g <= groups; g++) {
    const text = match[g];
    if (text !== undefined &&
        (text.length < spec.minLength || text.length > spec.maxLength)) {
      return null;
    }
  }
  return match;
}

// Returns the entry of the pattern that matches path from pos at node, or
// null, and records its captures. At each position, a literal child comes
// before the parameter children, in order, which come before a tail child.
// cap is the number of captures before node. Only nodes with wildcard
// children can need to try more than one child, and each node is tried at
// most once.
//
// path is the text that literals are compared with, which is folded when the
// trie folds case, and source is the original path, whose text parameter
// patterns test and captures take.
function matchNode(node, path, source, pos, cap, sep, select) {
  const length = path.length;
  while (node.param === null && node.tail === null) {
    if (pos === length) return matchEnd(node, cap, select);
    const child = literalChild(node, path, pos);
    if (child === null) return null;
    pos += child.label.length;
    node = child;
  }
  if (pos === length) {
    const entry = matchEnd(node, cap, select);
    if (entry !== null) return entry;
  } else {
    const child = literalChild(node, path, pos);
    if (child !== null) {
      const entry = matchNode(child, path, source, pos + child.label.length,
                              cap, sep, select);
      if (entry !== null) return entry;
    }
  }
  let param = node.param;
  if (param !== null) {
    let end = StringPrototypeIndexOf(path, sep, pos);
    if (end < 0) end = length;
    do {
      const spec = param.spec;
      if (spec.pattern === null) {
        // The common case, inlined.
        const width = end - pos;
        if (width >= spec.minLength && width <= spec.maxLength) {
          const entry = matchNode(param, path, source, end, cap + 1, sep,
                                  select);
          if (entry !== null) {
            captureStarts[cap] = pos;
            captureEnds[cap] = end;
            return entry;
          }
        }
      } else {
        const entry = matchPatternParam(param, path, source, pos, end, cap,
                                        sep, select);
        if (entry !== null) return entry;
      }
      param = param.nextParam;
    } while (param !== null);
  }
  if (node.tail !== null) {
    const entry = accept(node.tail.entry, select);
    if (entry !== null) {
      captureStarts[cap] = pos;
      captureEnds[cap] = length;
    }
    return entry;
  }
  return null;
}

// Returns the entry of the pattern that matches path from pos at param, a
// parameter with a pattern, or null. A separate function, so that matchNode()
// stays small.
function matchPatternParam(param, path, source, pos, end, cap, sep, select) {
  const match = testParam(param.spec, source, pos, end);
  if (match === null) return null;
  const groups = param.spec.groups;
  const entry = matchNode(param, path, source, end,
                          cap + (groups === 0 ? 1 : groups), sep, select);
  if (entry === null) return null;
  if (groups === 0) {
    captureStarts[cap] = pos;
    captureEnds[cap] = end;
  } else {
    for (let g = 0; g < groups; g++) {
      captureStarts[cap + g] = kGroupCapture;
      captureValues[cap + g] = match[g + 1];
    }
  }
  return entry;
}

// Appends the entries of all the patterns that match path from pos at node to
// out, in the order in which matchNode() would try them.
function matchAllNode(node, path, source, pos, sep, out) {
  const length = path.length;
  if (pos === length) {
    if (node.entry !== null) out[out.length] = node.entry;
    if (node.zeroTail !== null) out[out.length] = node.zeroTail;
  } else {
    const child = literalChild(node, path, pos);
    if (child !== null) {
      matchAllNode(child, path, source, pos + child.label.length, sep, out);
    }
  }
  if (node.param !== null) {
    let end = StringPrototypeIndexOf(path, sep, pos);
    if (end < 0) end = length;
    for (let param = node.param; param !== null; param = param.nextParam) {
      if (testParam(param.spec, source, pos, end) !== null) {
        matchAllNode(param, path, source, end, sep, out);
      }
    }
  }
  if (node.tail !== null) out[out.length] = node.tail.entry;
}

// Whether a parameter with spec a is tried before one with spec b: the one
// with the higher priority, and with equal priorities, one with a pattern
// before one without.
function comesBefore(a, b) {
  return a.priority > b.priority ||
    (a.priority === b.priority && a.pattern !== null && b.pattern === null);
}

// Returns the parameter child of node with spec, adding it if needed. See
// comesBefore() for the order of the parameters; it is otherwise the order in
// which they were added.
function paramChild(node, spec) {
  let before = null;
  for (let param = node.param; param !== null; param = param.nextParam) {
    if (param.spec === spec) return param;
    if (!comesBefore(spec, param.spec)) before = param;
  }
  const child = new PatternNode('', node);
  child.spec = spec;
  spec.uses++;
  if (before === null) {
    child.nextParam = node.param;
    node.param = child;
  } else {
    child.nextParam = before.nextParam;
    before.nextParam = child;
  }
  return child;
}

function isEmptyNode(node) {
  return node.entry === null && node.zeroTail === null &&
         node.kids.length === 0 && node.param === null && node.tail === null;
}

// Removes the empty nodes from node up towards the root, and the specs that
// no parameter node uses any more from specs.
function prune(node, specs) {
  while (node.parent !== null && isEmptyNode(node)) {
    const parent = node.parent;
    const spec = node.spec;
    if (spec !== null) {
      if (spec.key !== '' && --spec.uses === 0) {
        MapPrototypeDelete(specs, spec.key);
      }
      if (parent.param === node) {
        parent.param = node.nextParam;
      } else {
        let param = parent.param;
        while (param.nextParam !== node) param = param.nextParam;
        param.nextParam = node.nextParam;
      }
      node.nextParam = null;
    } else if (parent.tail === node) {
      parent.tail = null;
    } else {
      const index = findChar(parent.chars,
                             StringPrototypeCharCodeAt(node.label, 0));
      ArrayPrototypeSplice(parent.chars, index, 1);
      ArrayPrototypeSplice(parent.kids, index, 1);
    }
    node.parent = null;
    node = parent;
  }
}

// Parameter tokens are also the specs of parameter nodes (see
// PatternTrie.prototype.#intern()), which count the nodes that use them. The
// specs of the built-in syntaxes are shared by all tries, have an empty key,
// and are never removed.
function paramSpec(pattern, patternKey, groups, minLength, maxLength,
                   priority, key) {
  return {
    kind: kParam, pattern, patternKey, groups, minLength, maxLength,
    priority, key, uses: 0,
  };
}

const kPathParam = paramSpec(null, '', 0, 1, kUnbounded, 0, '');
const kMqttParam = paramSpec(null, '', 0, 0, kUnbounded, 0, '');
const kPathTail = { kind: kTail, minSegments: 1 };
const kMqttTail = { kind: kTail, minSegments: 0 };

// Returns the number of capture groups of pattern.
function countGroups(pattern, flags) {
  const source = RegExpPrototypeGetSource(pattern);
  return RegExpPrototypeExec(new RegExp(`${source}|`, flags), '').length - 1;
}

// Returns the flags of pattern without g, y and d, read from its internal
// slots rather than from properties that could have been changed.
function patternFlags(pattern) {
  let flags = '';
  if (RegExpPrototypeGetIgnoreCase(pattern)) flags += 'i';
  if (RegExpPrototypeGetMultiline(pattern)) flags += 'm';
  if (RegExpPrototypeGetDotAll(pattern)) flags += 's';
  if (RegExpPrototypeGetUnicode(pattern)) flags += 'u';
  if (RegExpPrototypeGetUnicodeSets(pattern)) flags += 'v';
  return flags;
}

function isLength(value) {
  return typeof value === 'number' &&
    ((value >= 0 && value === (value | 0)) || value === Infinity);
}

function invalidToken(index, property, expected, value) {
  return new ERR_INVALID_RETURN_PROPERTY_VALUE(
    expected, 'syntax', `[${index}]${property}`, value);
}

// Iterates over the entries of a PatternTrie in insertion order, with a live
// iterator of its Map of entries, so it follows the rules for Map iterators.
class PatternTrieIterator {
  #iterator;
  #kind = 0;

  constructor(iterator, kind) {
    this.#iterator = iterator;
    this.#kind = kind;
  }

  next() {
    const result = MapIteratorPrototypeNext(this.#iterator);
    if (result.done) return result;
    const entry = result.value;
    let value;
    if (this.#kind === kKeys) {
      value = entry.pattern;
    } else if (this.#kind === kValues) {
      value = entry.value;
    } else {
      value = [entry.pattern, entry.value];
    }
    return { value, done: false };
  }
}

setupIteratorClass(PatternTrieIterator, 'PatternTrie Iterator');

/**
 * A map from patterns with wildcards to values, which finds the pattern that
 * matches a path, as a router or a message broker does. Patterns and paths
 * are split into segments by a separator.
 */
class PatternTrie {
  #root = new PatternNode('', null);
  // Maps a string that describes a parameter spec to the spec, so that the
  // parameter nodes that match alike share one, and it is often cached.
  #specs = new SafeMap();
  // Maps each pattern to its entry: { pattern, value, keys, node, zeroNode }.
  #entries = new SafeMap();
  #separator = '/';
  #syntax = kPathSyntax;
  #parseFunction = null;
  #folding = kNoFolding;
  // The number of select functions running. See #checkNotMatching().
  #matching = 0;

  /**
   * @param {Iterable<[string, any]>} [entries]
   * @param {{
   *   separator?: string,
   *   syntax?: 'path' | 'mqtt' | Function,
   *   caseFolding?: 'none' | 'ascii',
   * }} [options]
   */
  constructor(entries = undefined, options = kEmptyObject) {
    validateObject(options, 'options');
    const { separator = '/', syntax = 'path', caseFolding = 'none' } = options;
    if (typeof syntax === 'function') {
      this.#syntax = kCustomSyntax;
      this.#parseFunction = syntax;
    } else {
      validateOneOf(syntax, 'options.syntax', ['path', 'mqtt']);
      this.#syntax = syntax === 'path' ? kPathSyntax : kMqttSyntax;
    }
    validateString(separator, 'options.separator');
    if (separator.length !== 1) {
      throw new ERR_INVALID_ARG_VALUE('options.separator', separator,
                                      'must be a single UTF-16 code unit');
    }
    if (this.#syntax !== kCustomSyntax) {
      const wildcards = syntax === 'path' ? ':*' : '+#';
      if (StringPrototypeIndexOf(wildcards, separator) !== -1) {
        throw new ERR_INVALID_ARG_VALUE(
          'options.separator', separator,
          `must not be a wildcard of the '${syntax}' syntax`);
      }
    }
    validateOneOf(caseFolding, 'options.caseFolding', ['none', 'ascii']);
    if (caseFolding === 'ascii') {
      const lower = StringPrototypeCharCodeAt(separator, 0) | 0x20;
      if (lower >= 0x61 && lower <= 0x7a) {
        // An ASCII letter would match its other case in literals but not
        // where it ends a parameter.
        throw new ERR_INVALID_ARG_VALUE(
          'options.separator', separator,
          "must not be a letter when options.caseFolding is 'ascii'");
      }
      this.#folding = kAsciiFolding;
    }
    this.#separator = separator;
    if (entries != null) {
      for (const entry of entries) {
        validateEntry(entry);
        this.set(entry[0], entry[1]);
      }
    }
  }

  /** @type {number} */
  get size() {
    return this.#entries.size;
  }

  /** @type {string} */
  get separator() {
    return this.#separator;
  }

  /** @type {'path' | 'mqtt' | Function} */
  get syntax() {
    if (this.#syntax === kCustomSyntax) return this.#parseFunction;
    return this.#syntax === kPathSyntax ? 'path' : 'mqtt';
  }

  /** @type {'none' | 'ascii'} */
  get caseFolding() {
    return this.#folding === kAsciiFolding ? 'ascii' : 'none';
  }

  // Splits pattern into tokens, which are literal strings and parameter and
  // tail tokens, and finds the keys of its captures. See #parseBuiltIn().
  #parse(pattern) {
    const parsed = this.#syntax === kCustomSyntax ?
      this.#parseCustom(pattern) : this.#parseBuiltIn(pattern);
    if (this.#folding === kAsciiFolding) {
      const tokens = parsed.tokens;
      for (let i = 0; i < tokens.length; i += 2) {
        tokens[i] = foldAscii(tokens[i]);
      }
    }
    return parsed;
  }

  // Returns { tokens, keys }, where tokens are [literal, token, literal,
  // token, ..., literal] and the literals can be empty.
  #parseBuiltIn(pattern) {
    const sep = this.#separator;
    const mqtt = this.#syntax === kMqttSyntax;
    const segments = StringPrototypeSplit(pattern, sep);
    const tokens = [];
    const keys = [];
    let literal = '';
    for (let k = 0; k < segments.length; k++) {
      const segment = segments[k];
      if (k > 0) literal += sep;
      let token = null;
      if (mqtt) {
        if (segment === '+') {
          token = kMqttParam;
        } else if (segment === '#') {
          token = kMqttTail;
        } else if (StringPrototypeIndexOf(segment, '+') !== -1 ||
                   StringPrototypeIndexOf(segment, '#') !== -1) {
          throw new ERR_INVALID_ARG_VALUE(
            'pattern', pattern, "can only use '+' and '#' as a whole level");
        }
      } else if (segment === '*') {
        token = kPathTail;
      } else if (StringPrototypeCharCodeAt(segment, 0) === 0x3a) {  // ':'
        if (segment.length === 1) {
          throw new ERR_INVALID_ARG_VALUE('pattern', pattern,
                                          'has a parameter without a name');
        }
        token = kPathParam;
      }
      if (token === null) {
        literal += segment;
        continue;
      }
      if (token.kind === kTail && k !== segments.length - 1) {
        throw new ERR_INVALID_ARG_VALUE(
          'pattern', pattern, 'can only have a tail wildcard at the end');
      }
      tokens[tokens.length] = literal;
      literal = '';
      tokens[tokens.length] = token;
      let key;
      if (token.kind === kTail) {
        key = mqtt ? '#' : '*';
      } else if (mqtt) {
        key = `${keys.length}`;
      } else {
        key = StringPrototypeSlice(segment, 1);
        for (let i = 0; i < keys.length; i++) {
          if (keys[i] === key) {
            throw new ERR_INVALID_ARG_VALUE(
              'pattern', pattern, `has two parameters named '${key}'`);
          }
        }
      }
      keys[keys.length] = key;
    }
    tokens[tokens.length] = literal;
    return { tokens, keys };
  }

  // Calls the syntax function and checks and converts its tokens.
  #parseCustom(pattern) {
    const parsed = FunctionPrototypeCall(this.#parseFunction, undefined,
                                         pattern);
    if (!ArrayIsArray(parsed)) {
      throw new ERR_INVALID_RETURN_VALUE('an array', 'syntax', parsed);
    }
    const sep = this.#separator;
    const tokens = [];
    const keys = [];
    let literal = '';
    const addKey = (key) => {
      for (let i = 0; i < keys.length; i++) {
        if (keys[i] === key) {
          throw new ERR_INVALID_ARG_VALUE(
            'pattern', pattern, `has two parameters named '${key}'`);
        }
      }
      keys[keys.length] = key;
    };
    for (let k = 0; k < parsed.length; k++) {
      const item = parsed[k];
      if (typeof item === 'string') {
        literal += item;
        continue;
      }
      if (item === null || typeof item !== 'object') {
        throw invalidToken(k, '', 'a string or an object', item);
      }
      const type = item.type;
      let token;
      if (type === 'param') {
        const { name, names, pattern: regexp, priority = 0 } = item;
        let { minLength = 1, maxLength = Infinity } = item;
        if (typeof priority !== 'number' || priority !== (priority | 0)) {
          throw invalidToken(k, '.priority', 'a 32-bit integer', priority);
        }
        if (!isLength(minLength) || minLength === Infinity) {
          throw invalidToken(k, '.minLength', 'an integer >= 0', minLength);
        }
        if (!isLength(maxLength) || maxLength < minLength) {
          throw invalidToken(k, '.maxLength',
                             'an integer >= minLength, or Infinity', maxLength);
        }
        if (minLength > kUnbounded) minLength = kUnbounded;
        if (maxLength > kUnbounded) maxLength = kUnbounded;
        let copy = null;
        let patternKey = '';
        let groups = 0;
        if (regexp !== undefined) {
          if (!isRegExp(regexp)) {
            throw invalidToken(k, '.pattern', 'a RegExp', regexp);
          }
          // A copy without the g and y flags, whose lastIndex is always 0,
          // and which no other code can change.
          const flags = patternFlags(regexp);
          const source = RegExpPrototypeGetSource(regexp);
          copy = new RegExp(source, flags);
          patternKey = `${flags}/${source}`;
          groups = countGroups(copy, flags);
        }
        if (names !== undefined) {
          if (name !== undefined) {
            throw invalidToken(k, '.name', 'undefined when names is given',
                               name);
          }
          if (!ArrayIsArray(names) || names.length === 0) {
            throw invalidToken(k, '.names', 'a non-empty array', names);
          }
          if (copy === null || groups !== names.length) {
            throw new ERR_INVALID_ARG_VALUE(
              'pattern', pattern,
              `was parsed into a parameter with ${names.length} names, ` +
              'which needs a pattern with as many capture groups');
          }
          for (let i = 0; i < names.length; i++) {
            if (typeof names[i] !== 'string') {
              throw invalidToken(k, `.names[${i}]`, 'a string', names[i]);
            }
            addKey(names[i]);
          }
        } else {
          if (typeof name !== 'string') {
            throw invalidToken(k, '.name', 'a string', name);
          }
          addKey(name);
          groups = 0;
        }
        token = paramSpec(copy, patternKey, groups, minLength, maxLength,
                          priority, '');
      } else if (type === 'tail') {
        const { name, minSegments = 1 } = item;
        if (typeof name !== 'string') {
          throw invalidToken(k, '.name', 'a string', name);
        }
        if (minSegments !== 0 && minSegments !== 1) {
          throw invalidToken(k, '.minSegments', '0 or 1', minSegments);
        }
        if (k !== parsed.length - 1) {
          throw new ERR_INVALID_ARG_VALUE(
            'pattern', pattern, 'can only have a tail wildcard at the end');
        }
        if (minSegments === 0 && tokens.length + literal.length > 0 &&
            StringPrototypeCharCodeAt(literal, literal.length - 1) !==
            StringPrototypeCharCodeAt(sep, 0)) {
          throw new ERR_INVALID_ARG_VALUE(
            'pattern', pattern,
            'can only have a tail with a minSegments of 0 at the start or ' +
            'after the separator');
        }
        addKey(name);
        token = minSegments === 0 ? kMqttTail : kPathTail;
      } else {
        throw invalidToken(k, '.type', "'param' or 'tail'", type);
      }
      tokens[tokens.length] = literal;
      literal = '';
      tokens[tokens.length] = token;
    }
    tokens[tokens.length] = literal;
    return { tokens, keys };
  }

  // Returns the node for the text from the last parameter (or the root) to
  // node, without its final separator, adding it if needed, or null if node
  // is the root or a parameter.
  #zeroTailNode(node) {
    const labels = [];
    let start = node;
    while (start.parent !== null && start.spec === null) {
      labels[labels.length] = start.label;
      start = start.parent;
    }
    let text = '';
    for (let i = labels.length - 1; i >= 0; i--) text += labels[i];
    if (text.length === 0) return null;
    return insertLiteral(start, StringPrototypeSlice(text, 0, text.length - 1));
  }

  // Returns the spec of the trie that matches like the parameter token, which
  // becomes that spec if the trie has none.
  #intern(token) {
    if (token === kPathParam || token === kMqttParam) return token;
    const key = `${token.minLength}/${token.maxLength}/${token.priority}/` +
      `${token.groups}/${token.patternKey}`;
    const spec = MapPrototypeGet(this.#specs, key);
    if (spec !== undefined) return spec;
    token.key = key;
    MapPrototypeSet(this.#specs, key, token);
    return token;
  }

  #checkNotMatching() {
    if (this.#matching !== 0) {
      throw new ERR_INVALID_STATE(
        'A PatternTrie cannot be changed while a select function runs');
    }
  }

  /**
   * Adds pattern, or sets its value if it is already in the trie. Throws if
   * a different pattern of the same shape, which differs only in the names
   * of its parameters, is in the trie.
   * @param {string} pattern
   * @param {any} value
   * @returns {this}
   */
  set(pattern, value) {
    validateString(pattern, 'pattern');
    this.#checkNotMatching();
    const existing = MapPrototypeGet(this.#entries, pattern);
    if (existing !== undefined) {
      existing.value = value;
      return this;
    }
    const { tokens, keys } = this.#parse(pattern);
    let node = this.#root;
    let tail = null;
    let beforeTail = null;
    for (let i = 0; i < tokens.length; i++) {
      const token = tokens[i];
      if (typeof token === 'string') {
        node = insertLiteral(node, token);
      } else if (token.kind === kParam) {
        node = paramChild(node, this.#intern(token));
      } else {
        tail = token;
        beforeTail = node;
        if (node.tail === null) node.tail = new PatternNode('', node);
        node = node.tail;
      }
    }
    if (node.entry !== null) {
      throw new ERR_INVALID_ARG_VALUE(
        'pattern', pattern,
        `conflicts with the pattern '${node.entry.pattern}'`);
    }
    const entry = { pattern, value, keys, node, zeroNode: null };
    if (tail !== null && tail.minSegments === 0) {
      const zeroNode = this.#zeroTailNode(beforeTail);
      if (zeroNode !== null) {
        zeroNode.zeroTail = entry;
        entry.zeroNode = zeroNode;
      }
    }
    node.entry = entry;
    reserveCaptures(keys.length);
    MapPrototypeSet(this.#entries, pattern, entry);
    return this;
  }

  /**
   * @param {string} pattern
   * @returns {any} The value of pattern, or undefined.
   */
  get(pattern) {
    const entry = MapPrototypeGet(this.#entries, pattern);
    return entry === undefined ? undefined : entry.value;
  }

  /**
   * @param {string} pattern
   * @returns {boolean}
   */
  has(pattern) {
    return MapPrototypeGet(this.#entries, pattern) !== undefined;
  }

  /**
   * @param {string} pattern
   * @returns {boolean} Whether pattern was in the trie.
   */
  delete(pattern) {
    this.#checkNotMatching();
    const entry = MapPrototypeGet(this.#entries, pattern);
    if (entry === undefined) return false;
    MapPrototypeDelete(this.#entries, pattern);
    entry.node.entry = null;
    prune(entry.node, this.#specs);
    if (entry.zeroNode !== null) {
      entry.zeroNode.zeroTail = null;
      prune(entry.zeroNode, this.#specs);
    }
    return true;
  }

  clear() {
    this.#checkNotMatching();
    MapPrototypeClear(this.#entries);
    MapPrototypeClear(this.#specs);
    this.#root = new PatternNode('', null);
  }

  // Whether path is an MQTT topic that starts with '$', such as those under
  // $SYS/, which a topic filter that starts with a wildcard must not match
  // (section 4.7.2 of the MQTT specification). Matching such a topic starts at
  // the literal child of the root, which skips the wildcards of the root.
  #isReserved(path) {
    return this.#syntax === kMqttSyntax &&
      StringPrototypeCharCodeAt(path, 0) === 0x24;  // '$'
  }

  // Returns the entry of the pattern that matches path, or null.
  #find(path, select) {
    // Folding the whole path once is cheaper than folding each code unit as
    // it is compared, and keeps the positions of the captures.
    const folded = this.#folding === kAsciiFolding ? foldAscii(path) : path;
    if (select !== undefined) validateFunction(select, 'select');
    let node = this.#root;
    let pos = 0;
    if (this.#isReserved(path)) {
      node = literalChild(node, folded, 0);
      if (node === null) return null;
      pos = node.label.length;
    }
    if (select === undefined) {
      return matchNode(node, folded, path, pos, 0, this.#separator, undefined);
    }
    this.#matching++;
    try {
      return matchNode(node, folded, path, pos, 0, this.#separator, select);
    } finally {
      this.#matching--;
    }
  }

  /**
   * Finds the pattern that matches path. If captures is given, it is set to
   * the text that the wildcards of the pattern matched, in order. If select
   * is given, it is called with the value and pattern of each pattern that
   * matches, from the most specific, until it returns a value other than
   * undefined.
   * @param {string} path
   * @param {string[]} [captures]
   * @param {Function} [select]
   * @returns {any} The value of the pattern, or what select returned for it,
   *   or undefined.
   */
  match(path, captures, select) {
    validateString(path, 'path');
    if (captures !== undefined) validateArray(captures, 'captures');
    const entry = this.#find(path, select);
    if (entry === null) return undefined;
    const count = entry.keys.length;
    if (captures !== undefined) {
      // Setting the length is slow even when it does not change it.
      if (captures.length !== count) captures.length = count;
      for (let i = 0; i < count; i++) captures[i] = captureText(path, i);
    } else {
      releaseCaptures(count);
    }
    if (select === undefined) return entry.value;
    const value = selected;
    selected = undefined;
    return value;
  }

  /**
   * Finds the pattern that matches path, like match().
   * @param {string} path
   * @param {Function} [select]
   * @returns {{ pattern: string, value: any, params: object } | undefined}
   */
  lookup(path, select) {
    validateString(path, 'path');
    const entry = this.#find(path, select);
    if (entry === null) return undefined;
    // Not { __proto__: null }, which would be in dictionary mode: slower to
    // create and to read.
    const params = ObjectCreate(kEmptyObject);
    const keys = entry.keys;
    for (let i = 0; i < keys.length; i++) {
      params[keys[i]] = captureText(path, i);
    }
    let value = entry.value;
    if (select !== undefined) {
      value = selected;
      selected = undefined;
    }
    return { pattern: entry.pattern, value, params };
  }

  /**
   * Finds all the patterns that match path, in the order in which match()
   * tries them.
   * @param {string} path
   * @returns {Array<[string, any]>}
   */
  matchAll(path) {
    validateString(path, 'path');
    const entries = [];
    const folded = this.#folding === kAsciiFolding ? foldAscii(path) : path;
    let node = this.#root;
    let pos = 0;
    if (this.#isReserved(path)) {
      node = literalChild(node, folded, 0);
      if (node === null) return entries;
      pos = node.label.length;
    }
    matchAllNode(node, folded, path, pos, this.#separator, entries);
    for (let i = 0; i < entries.length; i++) {
      entries[i] = [entries[i].pattern, entries[i].value];
    }
    return entries;
  }

  /**
   * Calls callback(value, pattern, trie) for each pattern, in insertion
   * order.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    const iterator = MapPrototypeValues(this.#entries);
    for (;;) {
      const result = MapIteratorPrototypeNext(iterator);
      if (result.done) return;
      const entry = result.value;
      FunctionPrototypeCall(callback, thisArg, entry.value, entry.pattern,
                            this);
    }
  }

  /** @returns {Iterator<string>} The patterns, in insertion order. */
  keys() {
    return new PatternTrieIterator(MapPrototypeValues(this.#entries), kKeys);
  }

  /** @returns {Iterator<any>} The values, in insertion order. */
  values() {
    return new PatternTrieIterator(MapPrototypeValues(this.#entries), kValues);
  }

  /** @returns {Iterator<[string, any]>} The entries, in insertion order. */
  entries() {
    return new PatternTrieIterator(MapPrototypeValues(this.#entries),
                                   kEntries);
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectTrie('PatternTrie', this.#entries.size, this.entries(),
                       depth, options, inspect);
  }
}

defineMethodAlias(PatternTrie, SymbolIterator, 'entries');
setToStringTag(PatternTrie, 'PatternTrie');

module.exports = {
  FrozenTrie,
  PatternTrie,
  Trie,
};
