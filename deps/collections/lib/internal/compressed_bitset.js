'use strict';

// CompressedBitSet, which is exported by bitset.js.

const {
  ArrayPrototypePush,
  ArrayPrototypeSplice,
  FunctionPrototypeCall,
  Int32Array,
  MathCeil,
  MathClz32,
  MathFloor,
  MathMax,
  MathMin,
  SymbolIterator,
  TypedArrayPrototypeCopyWithin,
  TypedArrayPrototypeFill,
  TypedArrayPrototypeSet,
  TypedArrayPrototypeSlice,
  TypedArrayPrototypeSort,
  Uint16Array,
  Uint32Array,
  Uint8Array,
} = require('./primordials');

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
  },
} = require('./errors');
const {
  countBits,
  isIndex,
  kMaxIndex,
  lowestBit,
  popcount,
  validateIndex,
  validateRange,
} = require('./bits');
const {
  validateFunction,
  validateInteger,
} = require('./validators');
const {
  customInspectSymbol,
} = require('./util');
const {
  defineMethodAlias,
  inspectStructure,
  kEntries,
  kValues,
  setToStringTag,
  setupIteratorClass,
} = require('./collections');
const { isUint8Array } = require('node:util/types');

// This is a Roaring bitmap, as described by Daniel Lemire et al., "Roaring
// Bitmaps: Implementation of an Optimized Software Library" (2018).
//
// ---------------------------------------------------------------------------
// Blocks
//
// The integers are divided into blocks of 65536 that share their upper 16 bits,
// the key of the block. A block holds the lower 16 bits of its members, in one
// of three ways:
//
// - kArray: a sorted array of the members, for up to 4096 of them.
// - kBitmap: 65536 bits, which take as much memory as an array of 4096 members.
// - kRuns: a sorted array of the first and the last member of each run of
//   consecutive members. There is at least one integer between two runs.
//
// So a block takes at most 8 KiB, and usually at most 2 bytes for each member.
//
// The way changes when a block no longer fits: an array that is full becomes
// runs if there are few of them, and a bitmap otherwise. To not go back and
// forth, a bitmap only becomes an array when it has lost many members. A bitmap
// does not become runs, unless it is full, as its runs would have to be counted.
// optimize() does that.

const kArray = 0;
const kBitmap = 1;
const kRuns = 2;

const kBlockSize = 2 ** 16;
const kWords = kBlockSize / 32;
const kMaxArray = 4096;
const kMinBitmap = 3072;
// The length of `values` for runs that take as much memory as a bitmap.
const kMaxRunValues = 4096;
const kInitialValues = 4;

class Block {
  constructor(type, size, values, length, words) {
    this.type = type;
    this.size = size; // The number of members.
    // The members, or the first and last members of runs, in the first `length`
    // elements. undefined for a bitmap.
    this.values = values;
    this.length = length;
    this.words = words; // undefined unless this is a bitmap.
  }
}

// Where operations put values until it is known how many there are.
const scratch = new Uint16Array(4 * kMaxArray);
const otherScratch = new Uint16Array(2 * kMaxArray);

function createRun(first, last) {
  const values = new Uint16Array(kInitialValues);
  values[0] = first;
  values[1] = last;
  return new Block(kRuns, last - first + 1, values, 2, undefined);
}

function cloneBlock(block) {
  if (block.type === kBitmap) {
    return new Block(kBitmap, block.size, undefined, 0,
                     TypedArrayPrototypeSlice(block.words));
  }
  return new Block(block.type, block.size,
                   TypedArrayPrototypeSlice(block.values, 0, block.length),
                   block.length, undefined);
}

// Returns the position of the first element that is >= value. The loop has no
// branch that depends on the elements, as the CPU could not predict it, which
// would take longer than reading them.
function lowerBound(values, start, end, value) {
  let length = end - start;
  while (length > 1) {
    const half = length >>> 1;
    // The sign bits of the difference select half or 0.
    start += half & ((values[start + half - 1] - value) >> 31);
    length -= half;
  }
  return length === 1 && values[start] < value ? start + 1 : start;
}

// Returns the position in values of the first run that ends at or after value.
function findRun(values, length, value) {
  let start = 0;
  let count = length >> 1;
  while (count > 1) {
    const half = count >>> 1;
    start += half & ((values[2 * (start + half) - 1] - value) >> 31);
    count -= half;
  }
  return 2 * (count === 1 && values[2 * start + 1] < value ? start + 1 : start);
}

function fillWords(words, first, last) {
  const w = first >>> 5;
  const end = last >>> 5;
  const firstMask = -1 << (first & 31);
  const lastMask = -1 >>> (31 - (last & 31));
  if (w === end) {
    words[w] |= firstMask & lastMask;
    return;
  }
  words[w] |= firstMask;
  if (end > w + 1) TypedArrayPrototypeFill(words, -1, w + 1, end);
  words[end] |= lastMask;
}

function wordsFrom(type, values, length) {
  const words = new Int32Array(kWords);
  if (type === kArray) {
    for (let i = 0; i < length; i++) {
      const value = values[i];
      words[value >>> 5] |= 1 << (value & 31);
    }
  } else {
    for (let i = 0; i < length; i += 2) {
      fillWords(words, values[i], values[i + 1]);
    }
  }
  return words;
}

function wordsOf(block) {
  return block.type === kBitmap ?
    block.words : wordsFrom(block.type, block.values, block.length);
}

function valuesFromWords(words, size) {
  const values = new Uint16Array(size);
  let i = 0;
  for (let w = 0; w < kWords; w++) {
    let word = words[w];
    while (word !== 0) {
      values[i++] = w * 32 + lowestBit(word);
      word &= word - 1;
    }
  }
  return values;
}

// Copies the runs of an array to target, and returns their length.
function runsFromArray(values, size, target) {
  let length = 0;
  let i = 0;
  while (i < size) {
    const first = values[i];
    let last = first;
    while (++i < size && values[i] === last + 1) last++;
    target[length++] = first;
    target[length++] = last;
  }
  return length;
}

function countRuns(block) {
  const { type, values, length, words } = block;
  if (type === kRuns) return length >> 1;
  let count = 0;
  if (type === kArray) {
    for (let i = 0; i < length; i++) {
      if (i === 0 || values[i] !== values[i - 1] + 1) count++;
    }
    return count;
  }
  // The members that do not come after another one.
  let previous = 0;
  for (let w = 0; w < kWords; w++) {
    const word = words[w];
    count += popcount(word & ~((word << 1) | (previous >>> 31)));
    previous = word;
  }
  return count;
}

// Replaces the contents of a block by those of another one.
function become(block, other) {
  block.type = other.type;
  block.size = other.size;
  block.values = other.values;
  block.length = other.length;
  block.words = other.words;
}

// The following return a block for the result of an operation, or undefined
// when it is empty.

function blockFromWords(words, size) {
  if (size === 0) return undefined;
  if (size === kBlockSize) return createRun(0, kBlockSize - 1);
  if (size > kMaxArray) return new Block(kBitmap, size, undefined, 0, words);
  return new Block(kArray, size, valuesFromWords(words, size), size, undefined);
}

function blockFromScratch(size) {
  if (size === 0) return undefined;
  if (size <= kMaxArray) {
    return new Block(kArray, size, TypedArrayPrototypeSlice(scratch, 0, size),
                     size, undefined);
  }
  return new Block(kBitmap, size, undefined, 0,
                   wordsFrom(kArray, scratch, size));
}

// Whether runs take less memory than an array or a bitmap.
function areRunsSmaller(runs, size) {
  return 2 * runs < MathMin(size, kMaxArray);
}

function blockFromRuns(runs, length) {
  let size = 0;
  for (let i = 0; i < length; i += 2) size += runs[i + 1] - runs[i] + 1;
  if (size === 0) return undefined;
  if (areRunsSmaller(length >> 1, size)) {
    return new Block(kRuns, size, TypedArrayPrototypeSlice(runs, 0, length),
                     length, undefined);
  }
  if (size > kMaxArray) {
    return new Block(kBitmap, size, undefined, 0,
                     wordsFrom(kRuns, runs, length));
  }
  const values = new Uint16Array(size);
  let n = 0;
  for (let i = 0; i < length; i += 2) {
    for (let value = runs[i]; value <= runs[i + 1]; value++) values[n++] = value;
  }
  return new Block(kArray, size, values, size, undefined);
}

function insertValues(block, position, count) {
  const { length } = block;
  let { values } = block;
  if (length + count > values.length) {
    values = new Uint16Array(2 * values.length + count);
    TypedArrayPrototypeSet(values, block.values);
    block.values = values;
  }
  if (position < length) {
    TypedArrayPrototypeCopyWithin(values, position + count, position, length);
  }
  block.length = length + count;
}

function removeValues(block, position, count) {
  TypedArrayPrototypeCopyWithin(block.values, position, position + count,
                                block.length);
  block.length -= count;
}

function hasValue(block, value) {
  const { type, values, length } = block;
  if (type === kArray) {
    const i = lowerBound(values, 0, length, value);
    return i < length && values[i] === value;
  }
  if (type === kBitmap) {
    return (block.words[value >>> 5] & (1 << (value & 31))) !== 0;
  }
  const i = findRun(values, length, value);
  return i < length && values[i] <= value;
}

// Returns whether value was added.
function addValue(block, value) {
  const { type, values, length } = block;
  if (type === kBitmap) {
    const { words } = block;
    const w = value >>> 5;
    const word = words[w];
    const updated = word | (1 << (value & 31));
    if (updated === word) return false;
    words[w] = updated;
    if (++block.size === kBlockSize) become(block, createRun(0, kBlockSize - 1));
    return true;
  }
  if (type === kArray) {
    // Members are often added in ascending order.
    const i = length === 0 || values[length - 1] < value ?
      length : lowerBound(values, 0, length, value);
    if (i < length && values[i] === value) return false;
    if (length === kMaxArray) {
      const runs = countRuns(block);
      become(block, runs <= kMaxRunValues / 4 ?
        blockFromRuns(scratch, runsFromArray(values, length, scratch)) :
        new Block(kBitmap, length, undefined, 0,
                  wordsFrom(kArray, values, length)));
      return addValue(block, value);
    }
    insertValues(block, i, 1);
    block.values[i] = value;
    block.size++;
    return true;
  }
  const i = findRun(values, length, value);
  if (i < length && values[i] <= value) return false;
  const afterPrevious = i > 0 && values[i - 1] === value - 1;
  const beforeNext = i < length && values[i] === value + 1;
  if (afterPrevious && beforeNext) {
    removeValues(block, i - 1, 2);
  } else if (afterPrevious) {
    values[i - 1] = value;
  } else if (beforeNext) {
    values[i] = value;
  } else {
    insertValues(block, i, 2);
    block.values[i] = value;
    block.values[i + 1] = value;
  }
  block.size++;
  if (block.length > kMaxRunValues) leaveRuns(block);
  return true;
}

function leaveRuns(block) {
  become(block, blockFromRuns(block.values, block.length));
}

// Returns whether value was deleted. The block can be empty afterwards.
function deleteValue(block, value) {
  const { type, values, length } = block;
  if (type === kBitmap) {
    const { words } = block;
    const w = value >>> 5;
    const word = words[w];
    const updated = word & ~(1 << (value & 31));
    if (updated === word) return false;
    words[w] = updated;
    if (--block.size < kMinBitmap) become(block, blockFromWords(words, block.size));
    return true;
  }
  if (type === kArray) {
    const i = lowerBound(values, 0, length, value);
    if (i === length || values[i] !== value) return false;
    removeValues(block, i, 1);
    block.size--;
    return true;
  }
  const i = findRun(values, length, value);
  if (i === length || values[i] > value) return false;
  const first = values[i];
  const last = values[i + 1];
  if (first === last) {
    removeValues(block, i, 2);
  } else if (first === value) {
    values[i] = value + 1;
  } else if (last === value) {
    values[i + 1] = value - 1;
  } else {
    insertValues(block, i + 1, 2);
    block.values[i + 1] = value - 1;
    block.values[i + 2] = value + 1;
  }
  block.size--;
  if (block.length > kMaxRunValues) leaveRuns(block);
  return true;
}

// Returns the smallest member that is >= value, or -1.
function nextValue(block, value) {
  const { type, values, length } = block;
  if (type === kArray) {
    const i = lowerBound(values, 0, length, value);
    return i < length ? values[i] : -1;
  }
  if (type === kRuns) {
    const i = findRun(values, length, value);
    if (i === length) return -1;
    return values[i] > value ? values[i] : value;
  }
  const { words } = block;
  let w = value >>> 5;
  let word = words[w] & (-1 << (value & 31));
  while (word === 0) {
    if (++w === kWords) return -1;
    word = words[w];
  }
  return w * 32 + lowestBit(word);
}

// Returns the largest member that is <= value, or -1.
function previousValue(block, value) {
  const { type, values, length } = block;
  if (type === kArray) {
    const i = lowerBound(values, 0, length, value);
    if (i < length && values[i] === value) return value;
    return i > 0 ? values[i - 1] : -1;
  }
  if (type === kRuns) {
    const i = findRun(values, length, value);
    if (i < length && values[i] <= value) return value;
    return i > 0 ? values[i - 1] : -1;
  }
  const { words } = block;
  let w = value >>> 5;
  let word = words[w] & (-1 >>> (31 - (value & 31)));
  while (word === 0) {
    if (--w < 0) return -1;
    word = words[w];
  }
  return w * 32 + 31 - MathClz32(word);
}

// Returns the smallest integer that is >= value and not a member. This is 65536
// when there is none in the block.
function nextMissingValue(block, value) {
  const { type, values, length } = block;
  if (type === kArray) {
    let i = lowerBound(values, 0, length, value);
    while (i < length && values[i] === value) {
      i++;
      value++;
    }
    return value;
  }
  if (type === kRuns) {
    const i = findRun(values, length, value);
    return i < length && values[i] <= value ? values[i + 1] + 1 : value;
  }
  const { words } = block;
  let w = value >>> 5;
  let word = ~words[w] & (-1 << (value & 31));
  while (word === 0) {
    if (++w === kWords) return kBlockSize;
    word = ~words[w];
  }
  return w * 32 + lowestBit(word);
}

// ---------------------------------------------------------------------------
// Operations on two blocks

const kUnion = 0;
const kIntersection = 1;
const kDifference = 2;
const kSymmetricDifference = 3;

// Whether the result has a value that is in neither block (bit 0), only in a
// (bit 1), only in b (bit 2), or in both (bit 3).
const kTruthTables = [0b1110, 0b1000, 0b0010, 0b0110];

// Combines two lists of runs into scratch, and returns the length.
function combineRuns(a, aLength, b, bLength, operation) {
  const table = kTruthTables[operation];
  const end = kBlockSize + 1; // After the end of a run up to 65535.
  let i = 0;
  let j = 0;
  let state = 0;
  let inside = false;
  let first = 0;
  let length = 0;
  for (;;) {
    // The next value at which a run of a starts, or at which one has ended.
    const nextA = i < aLength ? a[i] + (i & 1) : end;
    const nextB = j < bLength ? b[j] + (j & 1) : end;
    const value = nextA < nextB ? nextA : nextB;
    if (value === end) return length;
    if (nextA === value) {
      state ^= 1;
      i++;
    }
    if (nextB === value) {
      state ^= 2;
      j++;
    }
    const isInside = ((table >>> state) & 1) !== 0;
    if (isInside !== inside) {
      if (isInside) {
        first = value;
      } else {
        scratch[length++] = first;
        scratch[length++] = value - 1;
      }
      inside = isInside;
    }
  }
}

function unionArrays(a, aLength, b, bLength) {
  let i = 0;
  let j = 0;
  let n = 0;
  while (i < aLength && j < bLength) {
    const x = a[i];
    const y = b[j];
    scratch[n++] = x < y ? x : y;
    if (x <= y) i++;
    if (y <= x) j++;
  }
  while (i < aLength) scratch[n++] = a[i++];
  while (j < bLength) scratch[n++] = b[j++];
  return n;
}

function intersectArrays(a, aLength, b, bLength) {
  if (aLength > bLength) return intersectArrays(b, bLength, a, aLength);
  let j = 0;
  let n = 0;
  if (aLength * 32 < bLength) {
    // Search for the few members of a, instead of going through b.
    for (let i = 0; i < aLength; i++) {
      const x = a[i];
      j = lowerBound(b, j, bLength, x);
      if (j === bLength) break;
      if (b[j] === x) scratch[n++] = x;
    }
    return n;
  }
  let i = 0;
  while (i < aLength && j < bLength) {
    const x = a[i];
    const y = b[j];
    if (x === y) scratch[n++] = x;
    if (x <= y) i++;
    if (y <= x) j++;
  }
  return n;
}

// Finds the values that are in a but not in b, or in exactly one of them.
function subtractArrays(a, aLength, b, bLength, symmetric) {
  let i = 0;
  let j = 0;
  let n = 0;
  while (i < aLength && j < bLength) {
    const x = a[i];
    const y = b[j];
    if (x < y) {
      scratch[n++] = x;
    } else if (y < x && symmetric) {
      scratch[n++] = y;
    }
    if (x <= y) i++;
    if (y <= x) j++;
  }
  while (i < aLength) scratch[n++] = a[i++];
  if (symmetric) {
    while (j < bLength) scratch[n++] = b[j++];
  }
  return n;
}

// Copies the members of an array to scratch that are (when `included` is 1) or
// are not (when it is 0) in a block that is not an array.
function filterArray(array, block, included) {
  const { values, length } = array;
  let n = 0;
  if (block.type === kBitmap) {
    const { words } = block;
    for (let i = 0; i < length; i++) {
      const value = values[i];
      scratch[n] = value;
      n += ((words[value >>> 5] >>> (value & 31)) & 1) ^ included ^ 1;
    }
    return n;
  }
  const runs = block.values;
  const runsLength = block.length;
  let r = 0;
  for (let i = 0; i < length; i++) {
    const value = values[i];
    while (r < runsLength && runs[r + 1] < value) r += 2;
    const isIncluded = r < runsLength && runs[r] <= value ? 1 : 0;
    if (isIncluded === included) scratch[n++] = value;
  }
  return n;
}

function combineWords(words, a, b, operation) {
  let size = 0;
  switch (operation) {
    case kUnion:
      for (let i = 0; i < kWords; i++) size += popcount(words[i] = a[i] | b[i]);
      break;
    case kIntersection:
      for (let i = 0; i < kWords; i++) size += popcount(words[i] = a[i] & b[i]);
      break;
    case kDifference:
      for (let i = 0; i < kWords; i++) size += popcount(words[i] = a[i] & ~b[i]);
      break;
    default:
      for (let i = 0; i < kWords; i++) size += popcount(words[i] = a[i] ^ b[i]);
  }
  return size;
}

// Adds, deletes or toggles the members of an array.
function applyArray(words, size, array, operation) {
  const { values, length } = array;
  for (let i = 0; i < length; i++) {
    const value = values[i];
    const w = value >>> 5;
    const bit = 1 << (value & 31);
    const word = words[w];
    const updated = operation === kUnion ? word | bit :
      operation === kDifference ? word & ~bit : word ^ bit;
    if (updated !== word) size += (updated & bit) !== 0 ? 1 : -1;
    words[w] = updated;
  }
  return size;
}

// Whether an operation can change the first block, or has to leave it as it is.
const kNew = 0;
const kReuse = 1;

// Returns a new block, or undefined when the result is empty.
function combineBlocks(a, b, operation, reuse) {
  if (a.type === kArray && b.type === kArray) {
    const { values, length } = a;
    switch (operation) {
      case kUnion:
        return blockFromScratch(
          unionArrays(values, length, b.values, b.length));
      case kIntersection:
        return blockFromScratch(
          intersectArrays(values, length, b.values, b.length));
      default:
        return blockFromScratch(
          subtractArrays(values, length, b.values, b.length,
                         operation === kSymmetricDifference));
    }
  }
  if (a.type === kArray &&
      (operation === kIntersection || operation === kDifference)) {
    return blockFromScratch(
      filterArray(a, b, operation === kIntersection ? 1 : 0));
  }
  if (b.type === kArray && operation === kIntersection) {
    return blockFromScratch(filterArray(b, a, 1));
  }
  if (a.type !== kBitmap && b.type !== kBitmap) {
    // At least one of them has runs.
    let aValues = a.values;
    let aLength = a.length;
    let bValues = b.values;
    let bLength = b.length;
    if (a.type === kArray) {
      aLength = runsFromArray(aValues, aLength, otherScratch);
      aValues = otherScratch;
    } else if (b.type === kArray) {
      bLength = runsFromArray(bValues, bLength, otherScratch);
      bValues = otherScratch;
    }
    return blockFromRuns(
      scratch, combineRuns(aValues, aLength, bValues, bLength, operation));
  }
  if (a.type === kArray) {
    // The union or symmetric difference of an array and a bitmap.
    const words = TypedArrayPrototypeSlice(b.words);
    return blockFromWords(words, applyArray(words, b.size, a, operation));
  }
  // The words of a block with runs are new.
  const aWords = wordsOf(a);
  const canChange = reuse === kReuse || a.type === kRuns;
  if (b.type === kArray) {
    const words = canChange ? aWords : TypedArrayPrototypeSlice(aWords);
    return blockFromWords(words, applyArray(words, a.size, b, operation));
  }
  const words = canChange ? aWords : new Int32Array(kWords);
  return blockFromWords(words, combineWords(words, aWords, wordsOf(b), operation));
}

// Returns the number of members that two blocks have in common.
function countCommon(a, b) {
  if (a.type === kArray) {
    return b.type === kArray ?
      intersectArrays(a.values, a.length, b.values, b.length) :
      filterArray(a, b, 1);
  }
  if (b.type === kArray) return filterArray(b, a, 1);
  if (a.type === kBitmap && b.type === kBitmap) {
    const aWords = a.words;
    const bWords = b.words;
    let count = 0;
    for (let i = 0; i < kWords; i++) count += popcount(aWords[i] & bWords[i]);
    return count;
  }
  let count = 0;
  if (a.type === kRuns && b.type === kRuns) {
    const length =
      combineRuns(a.values, a.length, b.values, b.length, kIntersection);
    for (let i = 0; i < length; i += 2) count += scratch[i + 1] - scratch[i] + 1;
    return count;
  }
  const { words } = a.type === kBitmap ? a : b;
  const { values, length } = a.type === kBitmap ? b : a;
  for (let i = 0; i < length; i += 2) {
    const first = values[i];
    const last = values[i + 1];
    const w = first >>> 5;
    const end = last >>> 5;
    const firstMask = -1 << (first & 31);
    const lastMask = -1 >>> (31 - (last & 31));
    if (w === end) {
      count += popcount(words[w] & firstMask & lastMask);
    } else {
      count += popcount(words[w] & firstMask) + countBits(words, w + 1, end) +
        popcount(words[end] & lastMask);
    }
  }
  return count;
}

// ---------------------------------------------------------------------------
// Sets

// The contents of a set.
class State {
  constructor() {
    // The keys of the blocks in ascending order, and the blocks.
    this.keys = new Uint16Array(kInitialValues);
    this.blocks = [];
    this.size = 0;
    // Changes with each change to the set, so that iterators can tell.
    this.version = 0;
    // The position of the block that was used last.
    this.last = 0;
  }
}

// Returns the position of the block for a key, or that of the next one.
function findBlock(state, key) {
  const { keys, last } = state;
  const { length } = state.blocks;
  if (last < length && keys[last] === key) return last;
  const i = length > 0 && keys[length - 1] < key ?
    length : lowerBound(keys, 0, length, key);
  state.last = i;
  return i;
}

function hasBlock(state, position, key) {
  return position < state.blocks.length && state.keys[position] === key;
}

function insertBlock(state, position, key, block) {
  const { blocks } = state;
  const { length } = blocks;
  let { keys } = state;
  if (length === keys.length) {
    keys = new Uint16Array(2 * length);
    TypedArrayPrototypeSet(keys, state.keys);
    state.keys = keys;
  }
  if (position === length) {
    ArrayPrototypePush(blocks, block);
  } else {
    TypedArrayPrototypeCopyWithin(keys, position + 1, position, length);
    ArrayPrototypeSplice(blocks, position, 0, block);
  }
  keys[position] = key;
}

function removeBlock(state, position) {
  TypedArrayPrototypeCopyWithin(state.keys, position, position + 1,
                                state.blocks.length);
  ArrayPrototypeSplice(state.blocks, position, 1);
}

function appendBlock(state, key, block) {
  insertBlock(state, state.blocks.length, key, block);
  state.size += block.size;
}

// Returns whether index was added.
function addIndex(state, index) {
  const key = index >>> 16;
  const value = index & 0xffff;
  const i = findBlock(state, key);
  if (hasBlock(state, i, key)) {
    if (!addValue(state.blocks[i], value)) return false;
  } else {
    const values = new Uint16Array(kInitialValues);
    values[0] = value;
    insertBlock(state, i, key, new Block(kArray, 1, values, 1, undefined));
  }
  state.size++;
  state.version++;
  return true;
}

// Returns whether index was deleted.
function deleteIndex(state, index) {
  const key = index >>> 16;
  const i = findBlock(state, key);
  if (!hasBlock(state, i, key)) return false;
  const block = state.blocks[i];
  if (!deleteValue(block, index & 0xffff)) return false;
  if (block.size === 0) removeBlock(state, i);
  state.size--;
  state.version++;
  return true;
}

// Replaces the blocks for `count` keys from firstKey on by full blocks, or
// removes them. This takes one step, as moving the later blocks for each block
// would take quadratic time.
function changeWholeBlocks(state, firstKey, count, operation) {
  const { blocks } = state;
  const { length } = blocks;
  const from = lowerBound(state.keys, 0, length, firstKey);
  const to = lowerBound(state.keys, from, length, firstKey + count);
  for (let i = from; i < to; i++) state.size -= blocks[i].size;
  if (operation === kDifference) {
    if (from === to) return;
    TypedArrayPrototypeCopyWithin(state.keys, from, to, length);
    ArrayPrototypeSplice(blocks, from, to - from);
    state.version++;
    return;
  }

  const newLength = length - (to - from) + count;
  if (newLength > state.keys.length) {
    const keys = new Uint16Array(MathMax(newLength, 2 * state.keys.length));
    TypedArrayPrototypeSet(keys, state.keys);
    state.keys = keys;
  }
  TypedArrayPrototypeCopyWithin(state.keys, from + count, to, length);
  const later = ArrayPrototypeSplice(blocks, from, length - from);
  for (let i = 0; i < count; i++) {
    state.keys[from + i] = firstKey + i;
    ArrayPrototypePush(blocks, createRun(0, kBlockSize - 1));
  }
  for (let i = to - from; i < later.length; i++) {
    ArrayPrototypePush(blocks, later[i]);
  }
  state.size += count * kBlockSize;
  state.version++;
}

// Adds or deletes the integers from first to last, which are in one block.
function changePartOfBlock(state, first, last, operation) {
  const key = first >>> 16;
  const i = findBlock(state, key);
  const exists = hasBlock(state, i, key);
  if (operation === kDifference && !exists) return;
  const run = createRun(first & 0xffff, last & 0xffff);
  if (!exists) {
    insertBlock(state, i, key, run);
    state.size += run.size;
  } else {
    const block = state.blocks[i];
    const before = block.size;
    const result = combineBlocks(block, run, operation, kReuse);
    if (result === undefined) {
      removeBlock(state, i);
      state.size -= before;
    } else {
      state.blocks[i] = result;
      state.size += result.size - before;
    }
  }
  state.version++;
}

// Adds or deletes the integers from start to end - 1.
function changeRange(state, start, end, operation) {
  if (start === end) return;
  // The keys of the blocks that the range covers completely.
  const firstKey = MathCeil(start / kBlockSize);
  const endKey = MathFloor(end / kBlockSize);
  if (firstKey > endKey) {
    changePartOfBlock(state, start, end - 1, operation);
    return;
  }
  const wholeStart = firstKey * kBlockSize;
  const wholeEnd = endKey * kBlockSize;
  if (start < wholeStart) {
    changePartOfBlock(state, start, wholeStart - 1, operation);
  }
  if (firstKey < endKey) {
    changeWholeBlocks(state, firstKey, endKey - firstKey, operation);
  }
  if (wholeEnd < end) {
    changePartOfBlock(state, wholeEnd, end - 1, operation);
  }
}

function combineStates(a, b, operation, reuse) {
  const result = new State();
  const aBlocks = a.blocks;
  const bBlocks = b.blocks;
  const aKeys = a.keys;
  const bKeys = b.keys;
  let i = 0;
  let j = 0;
  while (i < aBlocks.length || j < bBlocks.length) {
    const aKey = i < aBlocks.length ? aKeys[i] : kBlockSize;
    const bKey = j < bBlocks.length ? bKeys[j] : kBlockSize;
    if (aKey < bKey) {
      if (operation !== kIntersection) {
        const block = aBlocks[i];
        appendBlock(result, aKey, reuse === kReuse ? block : cloneBlock(block));
      }
      i++;
    } else if (bKey < aKey) {
      if (operation === kUnion || operation === kSymmetricDifference) {
        appendBlock(result, bKey, cloneBlock(bBlocks[j]));
      }
      j++;
    } else {
      const block = combineBlocks(aBlocks[i++], bBlocks[j++], operation, reuse);
      if (block !== undefined) appendBlock(result, aKey, block);
    }
  }
  return result;
}

function isSubset(a, b) {
  if (a.size > b.size) return false;
  let j = 0;
  for (let i = 0; i < a.blocks.length; i++) {
    const block = a.blocks[i];
    const key = a.keys[i];
    while (j < b.blocks.length && b.keys[j] < key) j++;
    if (!hasBlock(b, j, key) || block.size > b.blocks[j].size ||
        countCommon(block, b.blocks[j]) !== block.size) {
      return false;
    }
  }
  return true;
}

// Goes through the members in ascending order. The set can change meanwhile: a
// cursor then continues after the last member that it returned.
class Cursor {
  constructor(state) {
    this.state = state;
    this.version = state.version;
    this.next = 0; // The smallest index that can be returned.
    this.position = -1; // Of the block
    this.block = undefined;
    this.base = 0; // The first index of the block
    // The position in `values`, or that of the word for a bitmap.
    this.i = 0;
    // The members of the word that are left, or the next member of the run.
    this.rest = 0;
    this.#load(0, 0);
  }

  // Continues with the first member of a block that is >= value.
  #load(position, value) {
    const { state } = this;
    this.position = position;
    if (position >= state.blocks.length) {
      this.block = undefined;
      return;
    }
    const block = state.blocks[position];
    this.block = block;
    this.base = state.keys[position] * kBlockSize;
    if (block.type === kArray) {
      this.i = lowerBound(block.values, 0, block.length, value);
    } else if (block.type === kBitmap) {
      this.i = value >>> 5;
      this.rest = block.words[this.i] & (-1 << (value & 31));
    } else {
      this.i = findRun(block.values, block.length, value);
      if (this.i < block.length) {
        const first = block.values[this.i];
        this.rest = first > value ? first : value;
      }
    }
  }

  // Returns the next member, or -1.
  read() {
    const { state } = this;
    if (state.version !== this.version) {
      this.version = state.version;
      if (this.next > kMaxIndex) return -1;
      const key = this.next >>> 16;
      const position = findBlock(state, key);
      this.#load(position,
                 hasBlock(state, position, key) ? this.next & 0xffff : 0);
    }
    for (;;) {
      const { block } = this;
      if (block === undefined) return -1;
      let value = -1;
      if (block.type === kArray) {
        if (this.i < block.length) value = block.values[this.i++];
      } else if (block.type === kBitmap) {
        let word = this.rest;
        if (word === 0) {
          const { words } = block;
          let w = this.i + 1;
          while (w < kWords && (word = words[w]) === 0) w++;
          this.i = w;
        }
        if (word !== 0) {
          value = this.i * 32 + lowestBit(word);
          this.rest = word & (word - 1);
        }
      } else if (this.i < block.length) {
        value = this.rest;
        if (value < block.values[this.i + 1]) {
          this.rest = value + 1;
        } else {
          this.i += 2;
          if (this.i < block.length) this.rest = block.values[this.i];
        }
      }
      if (value !== -1) {
        const index = this.base + value;
        this.next = index + 1;
        return index;
      }
      this.#load(this.position + 1, 0);
    }
  }
}

class CompressedBitSetIterator {
  #cursor;
  #kind = 0;

  constructor(state, kind) {
    this.#cursor = new Cursor(state);
    this.#kind = kind;
  }

  next() {
    const cursor = this.#cursor;
    const index = cursor === undefined ? -1 : cursor.read();
    if (index === -1) {
      this.#cursor = undefined; // It stays done.
      return { value: undefined, done: true };
    }
    return {
      value: this.#kind === kEntries ? [index, index] : index,
      done: false,
    };
  }
}

setupIteratorClass(CompressedBitSetIterator, 'CompressedBitSet Iterator');

// ---------------------------------------------------------------------------
// Serialization, in the portable format that is specified by
// https://github.com/RoaringBitmap/RoaringFormatSpec. All numbers are
// little-endian.
//
// - The number 12346 and the number of blocks as 32-bit integers, or if any
//   block has runs, 12347 and the number of blocks - 1 as 16-bit integers, and
//   then a bit for each block that tells whether it has runs.
// - The key and the size - 1 of each block, as 16-bit integers.
// - The position of each block in the bytes as a 32-bit integer. This is left
//   out if any block has runs and there are fewer than 4 blocks.
// - The blocks: an array of 16-bit integers for up to 4096 members, a bitmap for
//   more, or the number of runs and then the first member and the length - 1 of
//   each run, as 16-bit integers.

const kCookie = 12346;
const kRunsCookie = 12347;
const kMinPositions = 4;
const kBitmapBytes = kBlockSize / 8;

function write16(bytes, offset, value) {
  bytes[offset] = value;
  bytes[offset + 1] = value >>> 8;
}

function write32(bytes, offset, value) {
  write16(bytes, offset, value);
  write16(bytes, offset + 2, value >>> 16);
}

function read16(bytes, offset) {
  return bytes[offset] | (bytes[offset + 1] << 8);
}

function read32(bytes, offset) {
  return read16(bytes, offset) + read16(bytes, offset + 2) * kBlockSize;
}

function serializedLength(block) {
  if (block.type === kRuns) return 2 + 2 * block.length;
  return block.size <= kMaxArray ? 2 * block.size : kBitmapBytes;
}

function serialize(state) {
  const { keys, blocks } = state;
  const count = blocks.length;
  let hasRuns = false;
  let length = 0;
  for (let i = 0; i < count; i++) {
    if (blocks[i].type === kRuns) hasRuns = true;
    length += serializedLength(blocks[i]);
  }
  const hasPositions = !hasRuns || count >= kMinPositions;
  const flags = 4;
  let header = hasRuns ? flags + ((count + 7) >>> 3) : 8;
  let positions = header + 4 * count;
  let offset = positions + (hasPositions ? 4 * count : 0);
  const bytes = new Uint8Array(offset + length);
  if (hasRuns) {
    write16(bytes, 0, kRunsCookie);
    write16(bytes, 2, count - 1);
  } else {
    write32(bytes, 0, kCookie);
    write32(bytes, 4, count);
  }
  for (let i = 0; i < count; i++) {
    const block = blocks[i];
    const { type, size } = block;
    if (type === kRuns) bytes[flags + (i >>> 3)] |= 1 << (i & 7);
    write16(bytes, header, keys[i]);
    write16(bytes, header + 2, size - 1);
    header += 4;
    if (hasPositions) {
      write32(bytes, positions, offset);
      positions += 4;
    }
    if (type === kBitmap && size > kMaxArray) {
      const { words } = block;
      for (let w = 0; w < kWords; w++) write32(bytes, offset + 4 * w, words[w]);
    } else if (type === kRuns) {
      const { values } = block;
      write16(bytes, offset, block.length >> 1);
      for (let j = 0; j < block.length; j += 2) {
        write16(bytes, offset + 2 + 2 * j, values[j]);
        write16(bytes, offset + 4 + 2 * j, values[j + 1] - values[j]);
      }
    } else {
      const values = type === kArray ?
        block.values : valuesFromWords(block.words, size);
      for (let j = 0; j < size; j++) write16(bytes, offset + 2 * j, values[j]);
    }
    offset += serializedLength(block);
  }
  return bytes;
}

function invalidBytes(bytes) {
  return new ERR_INVALID_ARG_VALUE('bytes', bytes,
                                   'is not a valid serialized CompressedBitSet');
}

// Reads a block of `length` bytes. Returns undefined if it is not valid.
function deserializeBlock(bytes, offset, length, size, hasRuns) {
  if (hasRuns) {
    const runs = new Uint16Array((length - 2) >> 1);
    let end = 0; // Of the previous run
    let n = 0;
    for (let i = 0; i < runs.length; i += 2) {
      const first = read16(bytes, offset + 2 + 2 * i);
      const last = first + read16(bytes, offset + 4 + 2 * i);
      if (last >= kBlockSize || (n > 0 && first <= end)) return undefined;
      if (n > 0 && first === end + 1) {
        // Two runs without an integer between them are valid.
        runs[n - 1] = last;
      } else {
        runs[n++] = first;
        runs[n++] = last;
      }
      end = last;
    }
    const block = blockFromRuns(runs, n);
    return block !== undefined && block.size === size ? block : undefined;
  }
  if (size > kMaxArray) {
    const words = new Int32Array(kWords);
    for (let w = 0; w < kWords; w++) words[w] = read32(bytes, offset + 4 * w);
    if (countBits(words, 0, kWords) !== size) return undefined;
    return blockFromWords(words, size);
  }
  const values = new Uint16Array(size);
  for (let i = 0; i < size; i++) {
    values[i] = read16(bytes, offset + 2 * i);
    if (i > 0 && values[i] <= values[i - 1]) return undefined;
  }
  return new Block(kArray, size, values, size, undefined);
}

function deserialize(bytes) {
  if (!isUint8Array(bytes)) {
    throw new ERR_INVALID_ARG_TYPE('bytes', 'Uint8Array', bytes);
  }
  const { length } = bytes;
  if (length < 8) throw invalidBytes(bytes);
  const hasRuns = read16(bytes, 0) === kRunsCookie;
  if (!hasRuns && read32(bytes, 0) !== kCookie) throw invalidBytes(bytes);
  const count = hasRuns ? read16(bytes, 2) + 1 : read32(bytes, 4);
  const header = hasRuns ? 4 + ((count + 7) >>> 3) : 8;
  const positions = header + 4 * count;
  const hasPositions = !hasRuns || count >= kMinPositions;
  let offset = positions + (hasPositions ? 4 * count : 0);
  if (count > kBlockSize || offset > length) throw invalidBytes(bytes);
  const state = new State();
  let previousKey = -1;
  for (let i = 0; i < count; i++) {
    const key = read16(bytes, header + 4 * i);
    const size = read16(bytes, header + 4 * i + 2) + 1;
    const isRuns = hasRuns && (bytes[4 + (i >>> 3)] & (1 << (i & 7))) !== 0;
    if (key <= previousKey ||
        (hasPositions && read32(bytes, positions + 4 * i) !== offset) ||
        (isRuns && offset + 2 > length)) {
      throw invalidBytes(bytes);
    }
    previousKey = key;
    const blockLength = isRuns ? 2 + 4 * read16(bytes, offset) :
      size <= kMaxArray ? 2 * size : kBitmapBytes;
    if (offset + blockLength > length) throw invalidBytes(bytes);
    const block = deserializeBlock(bytes, offset, blockLength, size, isRuns);
    if (block === undefined) throw invalidBytes(bytes);
    appendBlock(state, key, block);
    offset += blockLength;
  }
  if (offset !== length) throw invalidBytes(bytes);
  return state;
}

/**
 * A set of integers from 0 to 2 ** 32 - 1, stored as a Roaring bitmap: each
 * block of 65536 integers is an array, a bitmap or a list of ranges, whichever
 * suits its members.
 */
class CompressedBitSet {
  #state = new State();

  /**
   * Creates a CompressedBitSet that holds the integers of an iterable.
   * @param {Iterable<number>} iterable
   * @returns {CompressedBitSet}
   */
  static from(iterable) {
    // Adding integers in ascending order only appends to blocks, so sort them
    // first if they are not.
    let items = new Uint32Array(64);
    let length = 0;
    let isSorted = true;
    for (const value of iterable) {
      validateIndex(value);
      if (length === items.length) {
        const grown = new Uint32Array(2 * length);
        TypedArrayPrototypeSet(grown, items);
        items = grown;
      }
      if (length > 0 && value < items[length - 1]) isSorted = false;
      items[length++] = value;
    }
    if (!isSorted) {
      items = TypedArrayPrototypeSlice(items, 0, length);
      TypedArrayPrototypeSort(items);
    }
    const set = new CompressedBitSet();
    const state = set.#state;
    for (let i = 0; i < length; i++) addIndex(state, items[i]);
    return set;
  }

  static #create(state) {
    const set = new CompressedBitSet();
    set.#state = state;
    return set;
  }

  /**
   * Creates a set from the result of toUint8Array(), or from a Roaring bitmap
   * that another library has serialized in the portable format.
   * @param {Uint8Array} bytes
   * @returns {CompressedBitSet}
   */
  static fromUint8Array(bytes) {
    return CompressedBitSet.#create(deserialize(bytes));
  }

  /**
   * The number of members.
   * @type {number}
   */
  get size() {
    return this.#state.size;
  }

  /**
   * Adds an integer to the set.
   * @param {number} index
   * @returns {CompressedBitSet} The set.
   */
  add(index) {
    validateIndex(index);
    addIndex(this.#state, index);
    return this;
  }

  /**
   * Removes an integer from the set.
   * @param {number} index
   * @returns {boolean} Whether the integer was in the set.
   */
  delete(index) {
    return isIndex(index) && deleteIndex(this.#state, index);
  }

  /**
   * @param {number} index
   * @returns {boolean} Whether the integer is in the set.
   */
  has(index) {
    if (!isIndex(index)) return false;
    const state = this.#state;
    const key = index >>> 16;
    const i = findBlock(state, key);
    return hasBlock(state, i, key) && hasValue(state.blocks[i], index & 0xffff);
  }

  /**
   * Adds an integer when it is not in the set, and removes it when it is.
   * @param {number} index
   * @returns {boolean} Whether the integer is in the set afterwards.
   */
  toggle(index) {
    validateIndex(index);
    if (deleteIndex(this.#state, index)) return false;
    return addIndex(this.#state, index);
  }

  // Replaces the contents.
  #assign(state) {
    const current = this.#state;
    current.keys = state.keys;
    current.blocks = state.blocks;
    current.size = state.size;
    current.last = 0;
    current.version++;
  }

  /** Removes all members. */
  clear() {
    this.#assign(new State());
  }

  /**
   * Adds the integers from start to end - 1.
   * @param {number} start
   * @param {number} end
   * @returns {CompressedBitSet} The set.
   */
  addRange(start, end) {
    validateRange(start, end);
    changeRange(this.#state, start, end, kUnion);
    return this;
  }

  /**
   * Removes the integers from start to end - 1.
   * @param {number} start
   * @param {number} end
   * @returns {CompressedBitSet} The set.
   */
  deleteRange(start, end) {
    validateRange(start, end);
    changeRange(this.#state, start, end, kDifference);
    return this;
  }

  /**
   * @param {number} from
   * @returns {number} The smallest member that is >= from, or -1.
   */
  nextSetBit(from) {
    validateInteger(from, 'from', 0);
    if (from > kMaxIndex) return -1;
    const state = this.#state;
    const key = from >>> 16;
    let i = findBlock(state, key);
    if (hasBlock(state, i, key)) {
      const value = nextValue(state.blocks[i], from & 0xffff);
      if (value !== -1) return key * kBlockSize + value;
      i++;
    }
    if (i === state.blocks.length) return -1;
    return state.keys[i] * kBlockSize + nextValue(state.blocks[i], 0);
  }

  /**
   * @param {number} from
   * @returns {number} The largest member that is <= from, or -1.
   */
  previousSetBit(from) {
    validateInteger(from, 'from', -1);
    if (from < 0) return -1;
    from = MathMin(from, kMaxIndex);
    const state = this.#state;
    const key = from >>> 16;
    const i = findBlock(state, key);
    if (hasBlock(state, i, key)) {
      const value = previousValue(state.blocks[i], from & 0xffff);
      if (value !== -1) return key * kBlockSize + value;
    }
    if (i === 0) return -1;
    return state.keys[i - 1] * kBlockSize +
      previousValue(state.blocks[i - 1], kBlockSize - 1);
  }

  /**
   * @param {number} from
   * @returns {number} The smallest integer that is >= from and not in the
   *   set, or -1 when there is none up to 2 ** 32 - 1.
   */
  nextClearBit(from) {
    validateInteger(from, 'from', 0);
    if (from > kMaxIndex) return -1;
    const state = this.#state;
    let key = from >>> 16;
    let value = from & 0xffff;
    let i = findBlock(state, key);
    while (hasBlock(state, i, key)) {
      value = nextMissingValue(state.blocks[i], value);
      if (value < kBlockSize) break;
      value = 0;
      key++;
      i++;
    }
    return key === kBlockSize ? -1 : key * kBlockSize + value;
  }

  static #stateOf(other) {
    if (typeof other !== 'object' || other === null || !(#state in other)) {
      throw new ERR_INVALID_ARG_TYPE('other', 'CompressedBitSet', other);
    }
    return other.#state;
  }

  #combine(other, operation) {
    return CompressedBitSet.#create(combineStates(
      this.#state, CompressedBitSet.#stateOf(other), operation, kNew));
  }

  #combineWith(other, operation) {
    const state = this.#state;
    this.#assign(combineStates(state, CompressedBitSet.#stateOf(other),
                               operation, kReuse));
    return this;
  }

  /**
   * @param {CompressedBitSet} other
   * @returns {CompressedBitSet} A new set with the members of either set.
   */
  union(other) {
    return this.#combine(other, kUnion);
  }

  /**
   * @param {CompressedBitSet} other
   * @returns {CompressedBitSet} A new set with the members of both sets.
   */
  intersection(other) {
    return this.#combine(other, kIntersection);
  }

  /**
   * @param {CompressedBitSet} other
   * @returns {CompressedBitSet} A new set with the members of this set that are
   *   not in other.
   */
  difference(other) {
    return this.#combine(other, kDifference);
  }

  /**
   * @param {CompressedBitSet} other
   * @returns {CompressedBitSet} A new set with the members of exactly one of the
   *   sets.
   */
  symmetricDifference(other) {
    return this.#combine(other, kSymmetricDifference);
  }

  /**
   * Adds the members of other to this set.
   * @param {CompressedBitSet} other
   * @returns {CompressedBitSet} This set.
   */
  unionWith(other) {
    return this.#combineWith(other, kUnion);
  }

  /**
   * Removes the members that are not in other from this set.
   * @param {CompressedBitSet} other
   * @returns {CompressedBitSet} This set.
   */
  intersectionWith(other) {
    return this.#combineWith(other, kIntersection);
  }

  /**
   * Removes the members of other from this set.
   * @param {CompressedBitSet} other
   * @returns {CompressedBitSet} This set.
   */
  differenceWith(other) {
    return this.#combineWith(other, kDifference);
  }

  /**
   * Toggles the members of other in this set.
   * @param {CompressedBitSet} other
   * @returns {CompressedBitSet} This set.
   */
  symmetricDifferenceWith(other) {
    return this.#combineWith(other, kSymmetricDifference);
  }

  /**
   * Counts the members that both sets have, without creating a set of them.
   * @param {CompressedBitSet} other
   * @returns {number}
   */
  intersectionSize(other) {
    const a = this.#state;
    const b = CompressedBitSet.#stateOf(other);
    let count = 0;
    let i = 0;
    let j = 0;
    while (i < a.blocks.length && j < b.blocks.length) {
      const aKey = a.keys[i];
      const bKey = b.keys[j];
      if (aKey === bKey) count += countCommon(a.blocks[i], b.blocks[j]);
      if (aKey <= bKey) i++;
      if (bKey <= aKey) j++;
    }
    return count;
  }

  /**
   * @param {CompressedBitSet} other
   * @returns {boolean} Whether every member of this set is in other.
   */
  isSubsetOf(other) {
    return isSubset(this.#state, CompressedBitSet.#stateOf(other));
  }

  /**
   * @param {CompressedBitSet} other
   * @returns {boolean} Whether every member of other is in this set.
   */
  isSupersetOf(other) {
    return isSubset(CompressedBitSet.#stateOf(other), this.#state);
  }

  /**
   * @param {CompressedBitSet} other
   * @returns {boolean} Whether the sets have no members in common.
   */
  isDisjointFrom(other) {
    const a = this.#state;
    const b = CompressedBitSet.#stateOf(other);
    let i = 0;
    let j = 0;
    while (i < a.blocks.length && j < b.blocks.length) {
      const aKey = a.keys[i];
      const bKey = b.keys[j];
      if (aKey === bKey && countCommon(a.blocks[i], b.blocks[j]) !== 0) {
        return false;
      }
      if (aKey <= bKey) i++;
      if (bKey <= aKey) j++;
    }
    return true;
  }

  /**
   * Stores each block in the way that takes the least memory, and releases
   * memory that is reserved for more members.
   * @returns {CompressedBitSet} The set.
   */
  optimize() {
    const state = this.#state;
    const { blocks } = state;
    for (let i = 0; i < blocks.length; i++) {
      const block = blocks[i];
      const { size } = block;
      if (areRunsSmaller(countRuns(block), size)) {
        if (block.type !== kRuns) {
          const values = block.type === kArray ?
            block.values : valuesFromWords(block.words, size);
          // There can be more members than fit in scratch, but not more runs.
          blocks[i] = blockFromRuns(scratch,
                                    runsFromArray(values, size, scratch));
        } else if (block.length < block.values.length) {
          blocks[i] = cloneBlock(block);
        }
      } else if (block.type === kRuns) {
        blocks[i] = blockFromRuns(block.values, block.length);
      } else if (block.type === kBitmap) {
        blocks[i] = blockFromWords(block.words, size);
      } else if (block.length < block.values.length) {
        blocks[i] = cloneBlock(block);
      }
    }
    state.keys = TypedArrayPrototypeSlice(state.keys, 0,
                                          blocks.length || kInitialValues);
    state.version++;
    return this;
  }

  /**
   * Serializes the set in the portable format for Roaring bitmaps.
   * @returns {Uint8Array}
   */
  toUint8Array() {
    return serialize(this.#state);
  }

  /**
   * Calls callback(value, value, set) for each member, in ascending order.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    const cursor = new Cursor(this.#state);
    for (let index = cursor.read(); index !== -1; index = cursor.read()) {
      FunctionPrototypeCall(callback, thisArg, index, index, this);
    }
  }

  /** @returns {Iterator<number>} The members, in ascending order. */
  values() {
    return new CompressedBitSetIterator(this.#state, kValues);
  }

  /** @returns {Iterator<[number, number]>} [member, member] pairs. */
  entries() {
    return new CompressedBitSetIterator(this.#state, kEntries);
  }

  [customInspectSymbol](depth, options, inspect) {
    const { size } = this.#state;
    const array = [];
    if (depth >= 0 || depth === null) {
      // The array then ends with '... n more items', without the other items.
      const max = options.maxArrayLength ?? 100;
      const cursor = new Cursor(this.#state);
      while (array.length < size && array.length <= max) {
        ArrayPrototypePush(array, cursor.read());
      }
      array.length = MathMin(size, kMaxIndex); // The maximum for an array.
    }
    return inspectStructure('CompressedBitSet', size, array, depth, options,
                            inspect);
  }
}

defineMethodAlias(CompressedBitSet, 'keys', 'values');
defineMethodAlias(CompressedBitSet, SymbolIterator, 'values');
setToStringTag(CompressedBitSet, 'CompressedBitSet');

module.exports = {
  CompressedBitSet,
};
