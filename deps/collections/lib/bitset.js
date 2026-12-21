'use strict';

const {
  ArrayBuffer,
  ArrayPrototypePush,
  FunctionPrototypeCall,
  Int32Array,
  MathCeil,
  MathClz32,
  MathMax,
  MathMin,
  SymbolIterator,
  TypedArrayPrototypeFill,
  TypedArrayPrototypeSet,
} = require('./internal/primordials');

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
  },
} = require('./internal/errors');
const {
  countBits,
  isIndex,
  kMaxIndex,
  lowestBit,
  popcount,
  validateIndex,
  validateRange,
} = require('./internal/bits');
const {
  CompressedBitSet,
} = require('./internal/compressed_bitset');
const {
  validateFunction,
  validateInteger,
} = require('./internal/validators');
const {
  customInspectSymbol,
} = require('./internal/util');
const {
  defineMethodAlias,
  kEntries,
  kValues,
  setToStringTag,
  setupIteratorClass,
} = require('./internal/collections');

// A full set takes 512 MiB.
const kInitialWords = 2;

// The words are an Int32Array rather than a Uint32Array so that reading a
// word gives the same int32 value that the bitwise operators produce.

// V8 stores the elements of a typed array of up to 64 bytes on the heap.
// A larger one needs its own backing store, which takes ten times as long to
// allocate and adds work for the garbage collector. So word arrays of
// middling size, as union() and friends return for small sets, are views on
// a shared slab instead, as Buffer does with its pool. A slab stays alive
// while any set uses part of it. The parts handed out are never reused, so
// they start out zeroed, and the words of a set are never exposed, so sets
// sharing a slab cannot see each other.
const kOnHeapWords = 16;
const kSlabWords = 2048;
const kMaxSlabWords = kSlabWords >> 3;
let slab;
let slabOffset = kSlabWords;

function allocateWords(n) {
  if (n <= kOnHeapWords || n > kMaxSlabWords) return new Int32Array(n);
  if (slabOffset + n > kSlabWords) {
    slab = new ArrayBuffer(kSlabWords * 4);
    slabOffset = 0;
  }
  const words = new Int32Array(slab, slabOffset * 4, n);
  slabOffset += n;
  return words;
}

// Returns the smallest member >= from, or -1.
function nextSetBit(words, from) {
  let w = from >>> 5;
  const length = words.length;
  if (w >= length) return -1;
  let word = words[w] & (-1 << (from & 31));
  while (word === 0) {
    if (++w === length) return -1;
    word = words[w];
  }
  return w * 32 + lowestBit(word);
}

function inspectStructure(name, size, array, depth, options, inspect) {
  if (depth < 0) return options.stylize(`[${name}]`, 'special');
  const opts = {
    ...options,
    depth: options.depth == null ? null : options.depth - 1,
  };
  return `${name}(${size}) ${inspect(array, opts)}`;
}

// Accessor for the private state of BitSet, set in its static block.
let bitSetState;

// Iteration follows the rules for Set iterators as far as an ordered set
// allows: members are visited in ascending order, and an iterator is live. It
// remembers the next index to look at, so members added after its position
// before it gets there are visited, members deleted before it reaches them
// are not, and members added behind its position are not. Once it has
// returned done, it stays done.
class BitSetIterator {
  #set;
  #kind = 0;
  #next = 0;

  constructor(set, kind) {
    this.#set = set;
    this.#kind = kind;
  }

  next() {
    const set = this.#set;
    if (set === undefined) return { value: undefined, done: true };
    const index = this.#next > kMaxIndex ? -1 :
      nextSetBit(bitSetState.words(set), this.#next);
    if (index === -1) {
      this.#set = undefined;
      return { value: undefined, done: true };
    }
    this.#next = index + 1;
    return {
      value: this.#kind === kEntries ? [index, index] : index,
      done: false,
    };
  }
}

setupIteratorClass(BitSetIterator, 'BitSet Iterator');

/**
 * A set of integers from 0 to 2 ** 32 - 1, stored as bits in a growable
 * Int32Array. add(), delete(), has() and toggle() take constant time, and the
 * set operations work on 32 members at a time.
 */
class BitSet {
  #words;
  #size = 0;

  /**
   * @param {number} [capacity] The number of indices, from 0, that the set
   *   can hold before it needs to grow.
   */
  constructor(capacity = 0) {
    validateInteger(capacity, 'capacity', 0, kMaxIndex + 1);
    this.#words = allocateWords(MathMax(kInitialWords,
                                        MathCeil(capacity / 32)));
  }

  /**
   * Creates a BitSet that holds the integers of an iterable.
   * @param {Iterable<number>} iterable
   * @returns {BitSet}
   */
  static from(iterable) {
    const set = new BitSet();
    for (const value of iterable) set.add(value);
    return set;
  }

  /**
   * The number of members.
   * @type {number}
   */
  get size() {
    return this.#size;
  }

  #grow(w) {
    const words = this.#words;
    const grown = allocateWords(MathMin(MathMax(w + 1, words.length * 2),
                                        2 ** 27));
    TypedArrayPrototypeSet(grown, words);
    this.#words = grown;
    return grown;
  }

  /**
   * Adds an integer to the set.
   * @param {number} index
   * @returns {BitSet} The set.
   */
  add(index) {
    validateIndex(index);
    const w = index >>> 5;
    let words = this.#words;
    if (w >= words.length) words = this.#grow(w);
    const word = words[w];
    const updated = word | (1 << (index & 31));
    if (updated !== word) {
      words[w] = updated;
      this.#size++;
    }
    return this;
  }

  /**
   * Removes an integer from the set.
   * @param {number} index
   * @returns {boolean} Whether the integer was in the set.
   */
  delete(index) {
    if (!isIndex(index)) return false;
    const w = index >>> 5;
    const words = this.#words;
    if (w >= words.length) return false;
    const word = words[w];
    const updated = word & ~(1 << (index & 31));
    if (updated === word) return false;
    words[w] = updated;
    this.#size--;
    return true;
  }

  /**
   * @param {number} index
   * @returns {boolean} Whether the integer is in the set.
   */
  has(index) {
    if (!isIndex(index)) return false;
    const w = index >>> 5;
    const words = this.#words;
    return w < words.length && (words[w] & (1 << (index & 31))) !== 0;
  }

  /**
   * Adds an integer when it is not in the set, and removes it when it is.
   * @param {number} index
   * @returns {boolean} Whether the integer is in the set afterwards.
   */
  toggle(index) {
    validateIndex(index);
    const w = index >>> 5;
    let words = this.#words;
    if (w >= words.length) words = this.#grow(w);
    const bit = 1 << (index & 31);
    const updated = words[w] ^ bit;
    words[w] = updated;
    if ((updated & bit) !== 0) {
      this.#size++;
      return true;
    }
    this.#size--;
    return false;
  }

  /** Removes all members. */
  clear() {
    TypedArrayPrototypeFill(this.#words, 0);
    this.#size = 0;
  }

  // Sets (when value is -1) or clears (when value is 0) the bits from start
  // to end - 1, and returns the change in size.
  #fillRange(start, end, value) {
    if (start >= end) return 0;
    const first = start >>> 5;
    const last = (end - 1) >>> 5;
    const words = this.#words;
    const firstMask = -1 << (start & 31);
    const lastMask = -1 >>> (31 - ((end - 1) & 31));
    let before;
    if (first === last) {
      const mask = firstMask & lastMask;
      before = popcount(words[first] & mask);
      words[first] = (words[first] & ~mask) | (value & mask);
    } else {
      before = popcount(words[first] & firstMask) +
        countBits(words, first + 1, last) + popcount(words[last] & lastMask);
      words[first] = (words[first] & ~firstMask) | (value & firstMask);
      TypedArrayPrototypeFill(words, value, first + 1, last);
      words[last] = (words[last] & ~lastMask) | (value & lastMask);
    }
    return (value === 0 ? 0 : end - start) - before;
  }

  /**
   * Adds the integers from start to end - 1.
   * @param {number} start
   * @param {number} end
   * @returns {BitSet} The set.
   */
  addRange(start, end) {
    validateRange(start, end);
    if (start < end) {
      const w = (end - 1) >>> 5;
      if (w >= this.#words.length) this.#grow(w);
      this.#size += this.#fillRange(start, end, -1);
    }
    return this;
  }

  /**
   * Removes the integers from start to end - 1.
   * @param {number} start
   * @param {number} end
   * @returns {BitSet} The set.
   */
  deleteRange(start, end) {
    validateRange(start, end);
    end = MathMin(end, this.#words.length * 32);
    this.#size += this.#fillRange(start, end, 0);
    return this;
  }

  /**
   * @param {number} from
   * @returns {number} The smallest member that is >= from, or -1.
   */
  nextSetBit(from) {
    validateInteger(from, 'from', 0);
    if (from > kMaxIndex) return -1;
    return nextSetBit(this.#words, from);
  }

  /**
   * @param {number} from
   * @returns {number} The largest member that is <= from, or -1.
   */
  previousSetBit(from) {
    validateInteger(from, 'from', -1);
    if (from < 0) return -1;
    const words = this.#words;
    let w;
    let word;
    if (from > kMaxIndex || (w = from >>> 5) >= words.length) {
      w = words.length - 1;
      word = words[w];
    } else {
      word = words[w] & (-1 >>> (31 - (from & 31)));
    }
    while (word === 0) {
      if (--w < 0) return -1;
      word = words[w];
    }
    return w * 32 + 31 - MathClz32(word);
  }

  /**
   * @param {number} from
   * @returns {number} The smallest integer that is >= from and not in the
   *   set, or -1 when there is none up to 2 ** 32 - 1.
   */
  nextClearBit(from) {
    validateInteger(from, 'from', 0);
    if (from > kMaxIndex) return -1;
    const words = this.#words;
    const length = words.length;
    let w = from >>> 5;
    if (w >= length) return from;
    let word = ~words[w] & (-1 << (from & 31));
    while (word === 0) {
      if (++w === length) return w * 32 > kMaxIndex ? -1 : w * 32;
      word = ~words[w];
    }
    return w * 32 + lowestBit(word);
  }

  #combine(other, operation, inPlace) {
    if (typeof other !== 'object' || other === null || !(#words in other)) {
      throw new ERR_INVALID_ARG_TYPE('other', 'BitSet', other);
    }
    const a = this.#words;
    const b = other.#words;
    const aLength = a.length;
    const bLength = b.length;
    let length;
    switch (operation) {
      case 0: // union
      case 3: // symmetric difference
        length = MathMax(aLength, bLength);
        break;
      case 1: // intersection
        length = MathMin(aLength, bLength);
        break;
      default: // difference
        length = aLength;
    }
    let target;
    if (!inPlace) {
      target = new BitSet(length * 32);
    } else {
      target = this;
      if (length > aLength) this.#grow(length - 1);
    }
    const words = target.#words;
    const common = MathMin(aLength, bLength);
    let size = 0;
    let i = 0;
    switch (operation) {
      case 0:
        for (; i < common; i++) size += popcount(words[i] = a[i] | b[i]);
        break;
      case 1:
        for (; i < common; i++) size += popcount(words[i] = a[i] & b[i]);
        break;
      case 2:
        for (; i < common; i++) size += popcount(words[i] = a[i] & ~b[i]);
        break;
      default:
        for (; i < common; i++) size += popcount(words[i] = a[i] ^ b[i]);
    }
    if (operation === 1) {
      // Words beyond the shorter set become empty.
      if (inPlace) TypedArrayPrototypeFill(words, 0, common);
    } else if (aLength > common) {
      if (!inPlace) {
        for (; i < aLength; i++) size += popcount(words[i] = a[i]);
      } else {
        size += countBits(words, common, aLength);
      }
    } else if (operation !== 2) {
      for (; i < bLength; i++) size += popcount(words[i] = b[i]);
    }
    target.#size = size;
    return target;
  }

  /**
   * @param {BitSet} other
   * @returns {BitSet} A new set with the members of either set.
   */
  union(other) {
    return this.#combine(other, 0, false);
  }

  /**
   * @param {BitSet} other
   * @returns {BitSet} A new set with the members of both sets.
   */
  intersection(other) {
    return this.#combine(other, 1, false);
  }

  /**
   * @param {BitSet} other
   * @returns {BitSet} A new set with the members of this set that are not in
   *   other.
   */
  difference(other) {
    return this.#combine(other, 2, false);
  }

  /**
   * @param {BitSet} other
   * @returns {BitSet} A new set with the members of exactly one of the sets.
   */
  symmetricDifference(other) {
    return this.#combine(other, 3, false);
  }

  /**
   * Adds the members of other to this set.
   * @param {BitSet} other
   * @returns {BitSet} This set.
   */
  unionWith(other) {
    return this.#combine(other, 0, true);
  }

  /**
   * Removes the members that are not in other from this set.
   * @param {BitSet} other
   * @returns {BitSet} This set.
   */
  intersectionWith(other) {
    return this.#combine(other, 1, true);
  }

  /**
   * Removes the members of other from this set.
   * @param {BitSet} other
   * @returns {BitSet} This set.
   */
  differenceWith(other) {
    return this.#combine(other, 2, true);
  }

  /**
   * Toggles the members of other in this set.
   * @param {BitSet} other
   * @returns {BitSet} This set.
   */
  symmetricDifferenceWith(other) {
    return this.#combine(other, 3, true);
  }

  #compare(other, operation) {
    if (typeof other !== 'object' || other === null || !(#words in other)) {
      throw new ERR_INVALID_ARG_TYPE('other', 'BitSet', other);
    }
    let a = this.#words;
    let b = other.#words;
    if (operation === 1) {
      // This set is a superset of other when other is a subset of it.
      const t = a;
      a = b;
      b = t;
    }
    const common = MathMin(a.length, b.length);
    if (operation === 2) {
      for (let i = 0; i < common; i++) {
        if ((a[i] & b[i]) !== 0) return false;
      }
      return true;
    }
    for (let i = 0; i < common; i++) {
      if ((a[i] & ~b[i]) !== 0) return false;
    }
    for (let i = common; i < a.length; i++) {
      if (a[i] !== 0) return false;
    }
    return true;
  }

  /**
   * @param {BitSet} other
   * @returns {boolean} Whether every member of this set is in other.
   */
  isSubsetOf(other) {
    return this.#compare(other, 0);
  }

  /**
   * @param {BitSet} other
   * @returns {boolean} Whether every member of other is in this set.
   */
  isSupersetOf(other) {
    return this.#compare(other, 1);
  }

  /**
   * @param {BitSet} other
   * @returns {boolean} Whether the sets have no members in common.
   */
  isDisjointFrom(other) {
    return this.#compare(other, 2);
  }

  /**
   * Calls callback(value, value, set) for each member, in ascending order.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    let words = this.#words;
    for (let w = 0; w < words.length; w++) {
      let word = words[w];
      while (word !== 0) {
        const bit = lowestBit(word);
        const index = w * 32 + bit;
        FunctionPrototypeCall(callback, thisArg, index, index, this);
        // The callback may have changed the set, or grown its words. Members
        // above index in this word are read again; -2 << 31 is 0.
        words = this.#words;
        const fresh = words[w] & (-2 << bit);
        // The same value, unless the callback changed this word. Comparing
        // the two lets the CPU go on with the next bit before the reread
        // completes, instead of waiting for it.
        const next = word & (word - 1);
        word = fresh === next ? next : fresh;
      }
    }
  }

  /** @returns {Iterator<number>} The members, in ascending order. */
  values() {
    return new BitSetIterator(this, kValues);
  }

  /** @returns {Iterator<[number, number]>} [member, member] pairs. */
  entries() {
    return new BitSetIterator(this, kEntries);
  }

  [customInspectSymbol](depth, options, inspect) {
    const array = [];
    const words = this.#words;
    for (let w = 0; w < words.length; w++) {
      let word = words[w];
      while (word !== 0) {
        ArrayPrototypePush(array, w * 32 + lowestBit(word));
        word &= word - 1;
      }
    }
    return inspectStructure('BitSet', this.#size, array, depth, options,
                            inspect);
  }

  static {
    // Not __proto__: null, which would put the object in dictionary mode,
    // where V8 cannot inline the accessors.
    bitSetState = {
      words: (set) => set.#words,
    };
  }
}

defineMethodAlias(BitSet, 'keys', 'values');
defineMethodAlias(BitSet, SymbolIterator, 'values');
setToStringTag(BitSet, 'BitSet');

module.exports = {
  BitSet,
  CompressedBitSet,
};
