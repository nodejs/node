'use strict';

const {
  ArrayPrototypeJoin,
  ArrayPrototypePop,
  ArrayPrototypePush,
  ArrayPrototypeShift,
  ArrayPrototypeSlice,
  ArrayPrototypeUnshift,
  FunctionPrototypeCall,
  MathCeil,
  MathFloor,
  MathMax,
  MathMin,
  MathTrunc,
  NumberIsNaN,
  StringPrototypeIncludes,
  StringPrototypeReplaceAll,
  SymbolIterator,
} = require('./internal/primordials');

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
    ERR_INVALID_STATE,
  },
} = require('./internal/errors');
const {
  validateFunction,
  validateObject,
  validateOneOf,
} = require('./internal/validators');
const {
  sortKeys,
  sortNumbers,
} = require('./internal/sort');
const {
  customInspectSymbol,
  kEmptyObject,
} = require('./internal/util');
const {
  defineMethodAlias,
  kEntries,
  kKeys,
  kValues,
  setToStringTag,
  setupIteratorClass,
} = require('./internal/collections');

// The maximum number of keys in a leaf and of children in a branch. Every
// node except the root holds at least half as many. See
// benchmark/collections/sortedmap.js for how this was chosen.
const kMaxNode = 64;
const kMinNode = kMaxNode >> 1;

// A range is removed by building the tree again without it when it holds more
// than one in this many keys. Removing a key takes about 8 times as long as
// copying one.
const kRebuildFraction = 8;

// Whether a tree's leaves hold values (SortedMap) or only keys (SortedSet).
const kKeysOnly = 0;
const kWithValues = 1;

// How a node that overflows is split. Appending at the end of the rightmost
// leaf (inserting keys in ascending order) keeps the left node full instead
// of leaving two half-full nodes behind, and prepending at the start of the
// leftmost leaf (descending order) keeps the right node full.
const kSplitEven = 0;
const kSplitAppend = 1;
const kSplitPrepend = 2;

// Bound kinds for range iteration.
const kUnbounded = 0;
const kInclusive = 1;
const kExclusive = 2;

// Iteration directions.
const kAscending = 0;
const kDescending = 1;

const kDefaultKeyTypes = ['number', 'string', 'bigint'];
const kBounds = ['[)', '[]', '()', '(]'];
const kOrders = ['ascending', 'descending'];

// A B+tree. Leaves hold the keys (and values) in sorted arrays and are linked
// in both directions for iteration. A branch with n children holds n - 1
// separator keys and the number of keys under each child, so finding the
// rank of a key or the key at an index takes O(log n) time. All leaves are
// at the same depth, `height` levels below the root.
class Leaf {
  constructor(keys, values) {
    this.keys = keys;
    this.values = values;
    this.prev = null;
    this.next = null;
  }
}

class Branch {
  constructor(keys, children, counts) {
    // keys[i] is a lower bound for the keys under children[i + 1], and every
    // key under children[i] is less than it.
    this.keys = keys;
    this.children = children;
    this.counts = counts;
  }
}

// Each array role (keys, values, children, counts) gets its own copy of these
// helpers. Sharing one keyed-store site across arrays of different elements
// kinds makes V8 generalize them all, which boxes numeric keys as HeapNumbers.
function insertKeyAt(array, index, value) {
  let i = array.length;
  array[i] = value;
  for (; i > index; i--) array[i] = array[i - 1];
  array[index] = value;
}

function removeKeyAt(array, index) {
  const last = array.length - 1;
  for (let i = index; i < last; i++) array[i] = array[i + 1];
  ArrayPrototypePop(array);
}

function insertValueAt(array, index, value) {
  let i = array.length;
  array[i] = value;
  for (; i > index; i--) array[i] = array[i - 1];
  array[index] = value;
}

function removeValueAt(array, index) {
  const last = array.length - 1;
  for (let i = index; i < last; i++) array[i] = array[i + 1];
  ArrayPrototypePop(array);
}

function insertChildAt(array, index, value) {
  let i = array.length;
  array[i] = value;
  for (; i > index; i--) array[i] = array[i - 1];
  array[index] = value;
}

function removeChildAt(array, index) {
  const last = array.length - 1;
  for (let i = index; i < last; i++) array[i] = array[i + 1];
  ArrayPrototypePop(array);
}

function insertCountAt(array, index, value) {
  let i = array.length;
  array[i] = value;
  for (; i > index; i--) array[i] = array[i - 1];
  array[index] = value;
}

function removeCountAt(array, index) {
  const last = array.length - 1;
  for (let i = index; i < last; i++) array[i] = array[i + 1];
  ArrayPrototypePop(array);
}

function sum(array) {
  let total = 0;
  for (let i = 0; i < array.length; i++) total += array[i];
  return total;
}

// Appends the items of source from start to end - 1 to target.
function appendRange(target, source, start, end) {
  for (let i = start; i < end; i++) target[target.length] = source[i];
}

// The bounds of a number among numbers, and below, those of any key. A shared
// function would see keys of several types in a process with trees of both
// numbers and strings, and V8 then no longer specializes its comparisons for
// numbers, which takes about three times as long.
function lowerBoundNumber(keys, key) {
  let lo = 0;
  let hi = keys.length;
  while (lo < hi) {
    const mid = (lo + hi) >>> 1;
    if (keys[mid] < key) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}

function upperBoundNumber(keys, key) {
  let lo = 0;
  let hi = keys.length;
  while (lo < hi) {
    const mid = (lo + hi) >>> 1;
    if (key < keys[mid]) hi = mid;
    else lo = mid + 1;
  }
  return lo;
}

// A comparator result is treated as Array.prototype.sort() treats it: less
// than zero, greater than zero, or otherwise (including NaN) equal.

// The index of the first key that is >= key.
function lowerBound(keys, key, cmp) {
  let lo = 0;
  let hi = keys.length;
  if (cmp === null) {
    if (typeof key === 'number') return lowerBoundNumber(keys, key);
    while (lo < hi) {
      const mid = (lo + hi) >>> 1;
      if (keys[mid] < key) lo = mid + 1;
      else hi = mid;
    }
  } else {
    while (lo < hi) {
      const mid = (lo + hi) >>> 1;
      if (cmp(keys[mid], key) < 0) lo = mid + 1;
      else hi = mid;
    }
  }
  return lo;
}

// The index of the first key that is > key.
function upperBound(keys, key, cmp) {
  let lo = 0;
  let hi = keys.length;
  if (cmp === null) {
    if (typeof key === 'number') return upperBoundNumber(keys, key);
    while (lo < hi) {
      const mid = (lo + hi) >>> 1;
      if (key < keys[mid]) hi = mid;
      else lo = mid + 1;
    }
  } else {
    while (lo < hi) {
      const mid = (lo + hi) >>> 1;
      if (cmp(keys[mid], key) > 0) hi = mid;
      else lo = mid + 1;
    }
  }
  return lo;
}

function defaultCompare(a, b) {
  return a < b ? -1 : (a > b ? 1 : 0);
}

// Converts an index the way Array.prototype.at() does.
function toIndex(index) {
  if (typeof index === 'number' && MathTrunc(index) === index) return index;
  index = +index;
  return NumberIsNaN(index) ? 0 : MathTrunc(index);
}

class Tree {
  constructor(cmp, withValues) {
    // The comparator, or null for the default ordering, which compares
    // keys with < directly.
    this.cmp = cmp;
    this.withValues = withValues;
    // With the default ordering, the type of every key in the tree, or ''
    // when it is empty.
    this.keyType = '';
    this.root = this.newLeaf();
    this.height = 0;
    this.size = 0;
    // Incremented whenever a key is added or removed, so that iterators know
    // to find their place again.
    this.mod = 0;
    // Set while a custom comparator runs during a change to the tree, which
    // the comparator must not change in turn.
    this.busy = 0;
    // The branches and child indices on the way to the leaf of the last
    // insert or remove.
    this.pathNodes = [];
    this.pathIndices = [];
    // Results of the seek methods.
    this.seekLeaf = null;
    this.seekIndex = 0;
  }

  newLeaf() {
    return new Leaf([], this.withValues === kWithValues ? [] : null);
  }

  // Throws if key cannot be ordered by the default ordering among the keys
  // that are in the tree.
  checkKey(key, name) {
    const type = typeof key;
    if (type !== this.keyType) {
      if (this.keyType !== '') {
        throw new ERR_INVALID_ARG_TYPE(name, this.keyType, key);
      }
      if (type !== 'number' && type !== 'string' && type !== 'bigint') {
        throw new ERR_INVALID_ARG_TYPE(name, kDefaultKeyTypes, key);
      }
    }
    if (NumberIsNaN(key)) {
      throw new ERR_INVALID_ARG_VALUE(name, key, 'must not be NaN');
    }
  }

  validate(key, name) {
    if (this.cmp === null) {
      const type = typeof key;
      if (type !== this.keyType || NumberIsNaN(key)) this.checkKey(key, name);
    }
  }

  compare(a, b) {
    const cmp = this.cmp;
    if (cmp === null) return defaultCompare(a, b);
    const result = cmp(a, b);
    return result < 0 ? -1 : (result > 0 ? 1 : 0);
  }

  enter() {
    if (this.busy !== 0) {
      throw new ERR_INVALID_STATE(
        'The structure cannot be changed by its compare function');
    }
  }

  findLeaf(key) {
    const cmp = this.cmp;
    let node = this.root;
    for (let h = this.height; h > 0; h--) {
      node = node.children[upperBound(node.keys, key, cmp)];
    }
    return node;
  }

  // Sets seekLeaf and seekIndex to where key is, and returns whether it is
  // there.
  find(key) {
    const cmp = this.cmp;
    const leaf = this.findLeaf(key);
    const keys = leaf.keys;
    const index = lowerBound(keys, key, cmp);
    this.seekLeaf = leaf;
    this.seekIndex = index;
    return index < keys.length &&
      (cmp === null ? keys[index] === key : !(cmp(keys[index], key) > 0));
  }

  firstLeaf() {
    let node = this.root;
    for (let h = this.height; h > 0; h--) node = node.children[0];
    return node;
  }

  lastLeaf() {
    let node = this.root;
    for (let h = this.height; h > 0; h--) {
      node = node.children[node.children.length - 1];
    }
    return node;
  }

  // Sets seekLeaf and seekIndex to the first key that is >= key (kInclusive)
  // or > key (kExclusive). seekLeaf is null when there is none.
  seekAfter(key, bound) {
    let leaf = this.findLeaf(key);
    let index = bound === kInclusive ?
      lowerBound(leaf.keys, key, this.cmp) :
      upperBound(leaf.keys, key, this.cmp);
    if (index === leaf.keys.length) {
      leaf = leaf.next;
      index = 0;
    }
    this.seekLeaf = leaf;
    this.seekIndex = index;
  }

  // Sets seekLeaf and seekIndex to the last key that is <= key (kInclusive)
  // or < key (kExclusive). seekLeaf is null when there is none.
  seekBefore(key, bound) {
    let leaf = this.findLeaf(key);
    let index = (bound === kInclusive ?
      upperBound(leaf.keys, key, this.cmp) :
      lowerBound(leaf.keys, key, this.cmp)) - 1;
    if (index < 0) {
      leaf = leaf.prev;
      if (leaf !== null) index = leaf.keys.length - 1;
    }
    this.seekLeaf = leaf;
    this.seekIndex = index;
  }

  // Sets seekLeaf and seekIndex to the key at index, 0 <= index < size.
  seekIndexOf(index) {
    let node = this.root;
    for (let h = this.height; h > 0; h--) {
      const counts = node.counts;
      let child = 0;
      while (index >= counts[child]) index -= counts[child++];
      node = node.children[child];
    }
    this.seekLeaf = node;
    this.seekIndex = index;
  }

  // The number of keys < key (kExclusive) or <= key (kInclusive).
  rank(key, bound) {
    const cmp = this.cmp;
    let node = this.root;
    let rank = 0;
    for (let h = this.height; h > 0; h--) {
      const child = upperBound(node.keys, key, cmp);
      const counts = node.counts;
      for (let i = 0; i < child; i++) rank += counts[i];
      node = node.children[child];
    }
    return rank + (bound === kExclusive ?
      lowerBound(node.keys, key, cmp) :
      upperBound(node.keys, key, cmp));
  }

  // Returns the leaf that holds key, or null, and sets seekIndex. This is
  // find() with a separate path for the default ordering, for get() and
  // has().
  lookup(key, name) {
    if (this.cmp !== null) return this.find(key) ? this.seekLeaf : null;
    const type = typeof key;
    if (type !== this.keyType || NumberIsNaN(key)) this.checkKey(key, name);
    return type === 'number' ? this.lookupNumber(key) : this.lookupOther(key);
  }

  // The same as lookupOther(), for the reason given at lowerBoundNumber().
  lookupNumber(key) {
    let node = this.root;
    for (let h = this.height; h > 0; h--) {
      const keys = node.keys;
      let lo = 0;
      let hi = keys.length;
      while (lo < hi) {
        const mid = (lo + hi) >>> 1;
        if (key < keys[mid]) hi = mid;
        else lo = mid + 1;
      }
      node = node.children[lo];
    }
    const keys = node.keys;
    let lo = 0;
    let hi = keys.length;
    while (lo < hi) {
      const mid = (lo + hi) >>> 1;
      if (keys[mid] < key) lo = mid + 1;
      else hi = mid;
    }
    // When lo === keys.length, keys[lo] is undefined, which is never a key
    // with the default ordering.
    if (keys[lo] !== key) return null;
    this.seekIndex = lo;
    return node;
  }

  lookupOther(key) {
    let node = this.root;
    for (let h = this.height; h > 0; h--) {
      const keys = node.keys;
      let lo = 0;
      let hi = keys.length;
      while (lo < hi) {
        const mid = (lo + hi) >>> 1;
        if (key < keys[mid]) hi = mid;
        else lo = mid + 1;
      }
      node = node.children[lo];
    }
    const keys = node.keys;
    let lo = 0;
    let hi = keys.length;
    while (lo < hi) {
      const mid = (lo + hi) >>> 1;
      if (keys[mid] < key) lo = mid + 1;
      else hi = mid;
    }
    // When lo === keys.length, keys[lo] is undefined, which is never a key
    // with the default ordering.
    if (keys[lo] !== key) return null;
    this.seekIndex = lo;
    return node;
  }

  get(key) {
    const leaf = this.lookup(key, 'key');
    if (leaf !== null) return leaf.values[this.seekIndex];
  }

  has(key, name) {
    return this.lookup(key, name) !== null;
  }

  // Returns whether key was added.
  insert(key, value, name) {
    if (this.cmp === null) {
      this.validate(key, name);
      if (key === 0) key = 0;  // Store -0 as 0, as Map does.
      return this.insertKey(key, value);
    }
    this.enter();
    this.busy = 1;
    try {
      return this.insertKey(key, value);
    } finally {
      this.busy = 0;
    }
  }

  insertKey(key, value) {
    const cmp = this.cmp;
    // Checked once here rather than in each call.
    const isNumber = cmp === null && typeof key === 'number';
    const height = this.height;
    const pathNodes = this.pathNodes;
    const pathIndices = this.pathIndices;
    let node = this.root;
    for (let d = 0; d < height; d++) {
      const child = isNumber ? upperBoundNumber(node.keys, key) :
        upperBound(node.keys, key, cmp);
      pathNodes[d] = node;
      pathIndices[d] = child;
      node = node.children[child];
    }
    const keys = node.keys;
    const index = isNumber ? lowerBoundNumber(keys, key) :
      lowerBound(keys, key, cmp);
    if (index < keys.length &&
        (cmp === null ? keys[index] === key : !(cmp(keys[index], key) > 0))) {
      if (node.values !== null) node.values[index] = value;
      return false;
    }
    insertKeyAt(keys, index, key);
    if (node.values !== null) insertValueAt(node.values, index, value);
    if (this.size++ === 0 && cmp === null) this.keyType = typeof key;
    this.mod++;
    for (let d = 0; d < height; d++) pathNodes[d].counts[pathIndices[d]]++;
    if (keys.length > kMaxNode) {
      let split = kSplitEven;
      if (index === kMaxNode && node.next === null) split = kSplitAppend;
      else if (index === 0 && node.prev === null) split = kSplitPrepend;
      this.splitLeaf(node, split);
    }
    return true;
  }

  splitLeaf(leaf, split) {
    const keys = leaf.keys;
    const values = leaf.values;
    const n = keys.length;
    let mid = n >> 1;
    if (split === kSplitAppend) mid = n - 1;
    else if (split === kSplitPrepend) mid = 1;
    const right = new Leaf(ArrayPrototypeSlice(keys, mid),
                           values === null ? null :
                             ArrayPrototypeSlice(values, mid));
    keys.length = mid;
    if (values !== null) values.length = mid;
    right.next = leaf.next;
    if (right.next !== null) right.next.prev = right;
    right.prev = leaf;
    leaf.next = right;
    this.insertChild(this.height - 1, right.keys[0], right, mid, n - mid,
                     split);
  }

  // Inserts child after the child at pathIndices[d] in pathNodes[d], which
  // was split in two with leftCount and rightCount keys.
  insertChild(d, separator, child, leftCount, rightCount, split) {
    if (d < 0) {
      this.root = new Branch([separator], [this.root, child],
                             [leftCount, rightCount]);
      if (this.pathNodes.length === this.height++) {
        ArrayPrototypePush(this.pathNodes, null);
        ArrayPrototypePush(this.pathIndices, 0);
      }
      return;
    }
    const parent = this.pathNodes[d];
    const index = this.pathIndices[d];
    insertKeyAt(parent.keys, index, separator);
    insertChildAt(parent.children, index + 1, child);
    parent.counts[index] = leftCount;
    insertCountAt(parent.counts, index + 1, rightCount);
    if (parent.children.length > kMaxNode) this.splitBranch(d, split);
  }

  splitBranch(d, split) {
    const node = this.pathNodes[d];
    const keys = node.keys;
    const children = node.children;
    const counts = node.counts;
    const n = children.length;
    // Every branch keeps at least two children, so every node below the
    // root has a sibling.
    let mid = n >> 1;
    if (split === kSplitAppend) mid = n - 2;
    else if (split === kSplitPrepend) mid = 2;
    const separator = keys[mid - 1];
    const right = new Branch(ArrayPrototypeSlice(keys, mid),
                             ArrayPrototypeSlice(children, mid),
                             ArrayPrototypeSlice(counts, mid));
    keys.length = mid - 1;
    children.length = mid;
    counts.length = mid;
    this.insertChild(d - 1, separator, right, sum(counts), sum(right.counts),
                     split);
  }

  // Returns whether key was removed.
  remove(key, name) {
    if (this.cmp === null) {
      this.validate(key, name);
      return this.removeKey(key);
    }
    this.enter();
    this.busy = 1;
    try {
      return this.removeKey(key);
    } finally {
      this.busy = 0;
    }
  }

  removeKey(key) {
    const cmp = this.cmp;
    // Checked once here rather than in each call.
    const isNumber = cmp === null && typeof key === 'number';
    const height = this.height;
    const pathNodes = this.pathNodes;
    const pathIndices = this.pathIndices;
    let node = this.root;
    for (let d = 0; d < height; d++) {
      const child = isNumber ? upperBoundNumber(node.keys, key) :
        upperBound(node.keys, key, cmp);
      pathNodes[d] = node;
      pathIndices[d] = child;
      node = node.children[child];
    }
    const keys = node.keys;
    const index = isNumber ? lowerBoundNumber(keys, key) :
      lowerBound(keys, key, cmp);
    if (index === keys.length ||
        (cmp === null ? keys[index] !== key : cmp(keys[index], key) > 0)) {
      return false;
    }
    this.removeFromLeaf(node, index);
    return true;
  }

  // Removes the key at index, 0 <= index < size.
  removeIndex(index) {
    this.enter();
    const pathNodes = this.pathNodes;
    const pathIndices = this.pathIndices;
    let node = this.root;
    for (let d = 0; d < this.height; d++) {
      const counts = node.counts;
      let child = 0;
      while (index >= counts[child]) index -= counts[child++];
      pathNodes[d] = node;
      pathIndices[d] = child;
      node = node.children[child];
    }
    this.removeFromLeaf(node, index);
  }

  // Removes the key at index in leaf, which is at the end of the path.
  removeFromLeaf(leaf, index) {
    const height = this.height;
    const pathNodes = this.pathNodes;
    const pathIndices = this.pathIndices;
    removeKeyAt(leaf.keys, index);
    if (leaf.values !== null) removeValueAt(leaf.values, index);
    if (--this.size === 0) this.keyType = '';
    this.mod++;
    for (let d = 0; d < height; d++) pathNodes[d].counts[pathIndices[d]]--;
    if (height === 0 || leaf.keys.length >= kMinNode) return;

    // Merge the leaf with a sibling, or move a key from the sibling, and do
    // the same for each branch above that ends up with too few children.
    let d = height - 1;
    let parent = pathNodes[d];
    let left = pathIndices[d] > 0 ? pathIndices[d] - 1 : 0;
    this.rebalanceLeaves(parent, left);
    while (--d >= 0 && parent.children.length < kMinNode) {
      parent = pathNodes[d];
      left = pathIndices[d] > 0 ? pathIndices[d] - 1 : 0;
      this.rebalanceBranches(parent, left);
    }
    const root = this.root;
    if (root.children.length === 1) {
      this.root = root.children[0];
      this.height--;
    }
  }

  // Rebalances the leaves at index and index + 1 in parent.
  rebalanceLeaves(parent, index) {
    const left = parent.children[index];
    const right = parent.children[index + 1];
    const leftKeys = left.keys;
    const rightKeys = right.keys;
    const leftValues = left.values;
    const rightValues = right.values;
    const counts = parent.counts;
    if (leftKeys.length + rightKeys.length <= kMaxNode) {
      for (let i = 0; i < rightKeys.length; i++) {
        ArrayPrototypePush(leftKeys, rightKeys[i]);
      }
      if (leftValues !== null) {
        for (let i = 0; i < rightValues.length; i++) {
          ArrayPrototypePush(leftValues, rightValues[i]);
        }
      }
      left.next = right.next;
      if (left.next !== null) left.next.prev = left;
      removeKeyAt(parent.keys, index);
      removeChildAt(parent.children, index + 1);
      counts[index] += counts[index + 1];
      removeCountAt(counts, index + 1);
    } else if (leftKeys.length < rightKeys.length) {
      ArrayPrototypePush(leftKeys, ArrayPrototypeShift(rightKeys));
      if (leftValues !== null) {
        ArrayPrototypePush(leftValues, ArrayPrototypeShift(rightValues));
      }
      parent.keys[index] = rightKeys[0];
      counts[index]++;
      counts[index + 1]--;
    } else {
      ArrayPrototypeUnshift(rightKeys, ArrayPrototypePop(leftKeys));
      if (leftValues !== null) {
        ArrayPrototypeUnshift(rightValues, ArrayPrototypePop(leftValues));
      }
      parent.keys[index] = rightKeys[0];
      counts[index]--;
      counts[index + 1]++;
    }
  }

  // Rebalances the branches at index and index + 1 in parent.
  rebalanceBranches(parent, index) {
    const left = parent.children[index];
    const right = parent.children[index + 1];
    const counts = parent.counts;
    if (left.children.length + right.children.length <= kMaxNode) {
      ArrayPrototypePush(left.keys, parent.keys[index]);
      for (let i = 0; i < right.keys.length; i++) {
        ArrayPrototypePush(left.keys, right.keys[i]);
      }
      for (let i = 0; i < right.children.length; i++) {
        ArrayPrototypePush(left.children, right.children[i]);
        ArrayPrototypePush(left.counts, right.counts[i]);
      }
      removeKeyAt(parent.keys, index);
      removeChildAt(parent.children, index + 1);
      counts[index] += counts[index + 1];
      removeCountAt(counts, index + 1);
    } else if (left.children.length < right.children.length) {
      ArrayPrototypePush(left.keys, parent.keys[index]);
      parent.keys[index] = ArrayPrototypeShift(right.keys);
      ArrayPrototypePush(left.children, ArrayPrototypeShift(right.children));
      const count = ArrayPrototypeShift(right.counts);
      ArrayPrototypePush(left.counts, count);
      counts[index] += count;
      counts[index + 1] -= count;
    } else {
      ArrayPrototypeUnshift(right.keys, parent.keys[index]);
      parent.keys[index] = ArrayPrototypePop(left.keys);
      ArrayPrototypeUnshift(right.children, ArrayPrototypePop(left.children));
      const count = ArrayPrototypePop(left.counts);
      ArrayPrototypeUnshift(right.counts, count);
      counts[index] -= count;
      counts[index + 1] += count;
    }
  }

  clear() {
    this.enter();
    this.root = this.newLeaf();
    this.height = 0;
    if (this.size !== 0) {
      this.size = 0;
      this.mod++;
    }
    this.keyType = '';
    // These refer to nodes of the old tree, and would keep it alive.
    this.pathNodes = [];
    this.pathIndices = [];
    this.seekLeaf = null;
  }

  // Validates and collects the keys and values of an iterable, sorts them
  // and builds the tree from the bottom up. The tree must be empty.
  load(iterable) {
    const withValues = this.withValues === kWithValues;
    const name = withValues ? 'key' : 'value';
    const keys = [];
    const values = withValues ? [] : null;
    let sorted = true;
    for (const item of iterable) {
      let key = item;
      if (withValues) {
        if (item === null ||
            (typeof item !== 'object' && typeof item !== 'function')) {
          throw new ERR_INVALID_ARG_TYPE('entry', 'Object', item);
        }
        key = item[0];
        ArrayPrototypePush(values, item[1]);
      }
      if (this.cmp === null) {
        this.validate(key, name);
        if (key === 0) key = 0;
        this.keyType = typeof key;
      }
      if (sorted && keys.length > 0 &&
          this.compare(keys[keys.length - 1], key) >= 0) {
        sorted = false;
      }
      ArrayPrototypePush(keys, key);
    }
    this.keyType = '';
    if (keys.length === 0) return;
    if (sorted) {
      this.build(keys, values);
      return;
    }
    // Sort the indices, which is stable, and keep the first key and the last
    // value of each run of equal keys, as inserting them in turn would.
    const order = this.cmp === null && typeof keys[0] === 'number' ?
      sortNumbers(keys, keys.length) :
      sortKeys(keys, keys.length, this.cmp);
    const sortedKeys = [];
    const sortedValues = withValues ? [] : null;
    for (let i = 0; i < order.length; i++) {
      const j = order[i];
      if (sortedKeys.length > 0 &&
          this.compare(sortedKeys[sortedKeys.length - 1], keys[j]) === 0) {
        if (withValues) sortedValues[sortedValues.length - 1] = values[j];
        continue;
      }
      ArrayPrototypePush(sortedKeys, keys[j]);
      if (withValues) ArrayPrototypePush(sortedValues, values[j]);
    }
    this.build(sortedKeys, sortedValues);
  }

  // Builds the tree from strictly ascending keys, with full nodes.
  build(keys, values) {
    const n = keys.length;
    this.size = n;
    this.mod++;
    if (this.cmp === null) this.keyType = typeof keys[0];
    if (n <= kMaxNode) {
      this.root = new Leaf(keys, values);
      return;
    }
    let nodes = [];
    let mins = [];
    let counts = [];
    let count = MathCeil(n / kMaxNode);
    let base = MathFloor(n / count);
    let extra = n % count;
    let prev = null;
    for (let i = 0, start = 0; i < count; i++) {
      const end = start + base + (i < extra ? 1 : 0);
      const leaf = new Leaf(ArrayPrototypeSlice(keys, start, end),
                            values === null ? null :
                              ArrayPrototypeSlice(values, start, end));
      leaf.prev = prev;
      if (prev !== null) prev.next = leaf;
      prev = leaf;
      ArrayPrototypePush(nodes, leaf);
      ArrayPrototypePush(mins, keys[start]);
      ArrayPrototypePush(counts, end - start);
      start = end;
    }
    let height = 0;
    while (nodes.length > 1) {
      const m = nodes.length;
      const parents = [];
      const parentMins = [];
      const parentCounts = [];
      count = MathCeil(m / kMaxNode);
      base = MathFloor(m / count);
      extra = m % count;
      for (let i = 0, start = 0; i < count; i++) {
        const end = start + base + (i < extra ? 1 : 0);
        const childCounts = ArrayPrototypeSlice(counts, start, end);
        ArrayPrototypePush(parents, new Branch(
          ArrayPrototypeSlice(mins, start + 1, end),
          ArrayPrototypeSlice(nodes, start, end),
          childCounts));
        ArrayPrototypePush(parentMins, mins[start]);
        ArrayPrototypePush(parentCounts, sum(childCounts));
        start = end;
      }
      nodes = parents;
      mins = parentMins;
      counts = parentCounts;
      height++;
    }
    this.root = nodes[0];
    this.height = height;
    while (this.pathNodes.length < height) {
      ArrayPrototypePush(this.pathNodes, null);
      ArrayPrototypePush(this.pathIndices, 0);
    }
  }

  // Removes the keys in a range and returns how many were removed.
  removeRange(low, high, options) {
    const { lowBound, highBound } = parseRangeOptions(this, low, high,
                                                      options);
    const start = lowBound === kUnbounded ? 0 :
      this.rank(low, lowBound === kInclusive ? kExclusive : kInclusive);
    const end = highBound === kUnbounded ? this.size :
      this.rank(high, highBound === kInclusive ? kInclusive : kExclusive);
    const count = MathMax(0, end - start);
    if (count > kMaxNode && count > this.size / kRebuildFraction) {
      this.rebuildWithout(start, end);
    } else {
      for (let i = 0; i < count; i++) this.removeIndex(start);
    }
    return count;
  }

  // Removes the keys at the indices from start to end - 1 by building the tree
  // again from the others.
  rebuildWithout(start, end) {
    this.enter();
    const keys = [];
    const values = this.withValues === kWithValues ? [] : null;
    let index = 0;
    for (let leaf = this.firstLeaf(); leaf !== null; leaf = leaf.next) {
      const length = leaf.keys.length;
      // The keys of this leaf from index from to index to - 1 are removed.
      const from = MathMin(MathMax(start - index, 0), length);
      const to = MathMin(MathMax(end - index, 0), length);
      appendRange(keys, leaf.keys, 0, from);
      appendRange(keys, leaf.keys, to, length);
      if (values !== null) {
        appendRange(values, leaf.values, 0, from);
        appendRange(values, leaf.values, to, length);
      }
      index += length;
    }
    this.clear();
    if (keys.length > 0) this.build(keys, values);
  }
}

function makeEntry(tree, leaf, index) {
  if (leaf === null) return undefined;
  return tree.withValues === kWithValues ?
    [leaf.keys[index], leaf.values[index]] : leaf.keys[index];
}

function parseRangeOptions(tree, low, high, options) {
  validateObject(options, 'options');
  const { bounds = '[)', order = 'ascending' } = options;
  validateOneOf(bounds, 'options.bounds', kBounds);
  validateOneOf(order, 'options.order', kOrders);
  let lowBound = kUnbounded;
  let highBound = kUnbounded;
  if (low !== undefined) {
    tree.validate(low, 'low');
    lowBound = bounds[0] === '[' ? kInclusive : kExclusive;
  }
  if (high !== undefined) {
    tree.validate(high, 'high');
    highBound = bounds[1] === ']' ? kInclusive : kExclusive;
  }
  return {
    lowBound,
    highBound,
    direction: order === 'ascending' ? kAscending : kDescending,
  };
}

// Iteration follows the rules for Map iterators as far as an ordered
// structure allows: an iterator is live, and visits the keys in order. It
// remembers the last key that it returned and where that key was. When keys
// have been added or removed since, it finds its place again by looking up
// the first key after (or, in descending order, before) the last key it
// returned. So a key that is added during iteration is visited if it comes
// after the current position, and a key that is removed before the iterator
// reaches it is not visited. Once an iterator has returned done, it stays
// done.
class SortedIterator {
  #tree;
  #kind = 0;
  #direction = 0;
  #leaf = null;
  #index = 0;
  // -1 so that the first call to next() finds the start of the range.
  #mod = -1;
  #started = false;
  // Starts as a Smi (and #finish() resets it to one) so that V8 can track the
  // field as a double while keys are numbers, and update it without boxing.
  #last = 0;
  #start;
  #startBound = 0;
  #end;
  #endBound = 0;

  constructor(tree, kind, direction, start, startBound, end, endBound) {
    this.#tree = tree;
    this.#kind = kind;
    this.#direction = direction;
    this.#start = start;
    this.#startBound = startBound;
    this.#end = end;
    this.#endBound = endBound;
  }

  #seek(tree) {
    const mod = tree.mod;
    if (this.#direction === kAscending) {
      if (this.#started) {
        tree.seekAfter(this.#last, kExclusive);
      } else if (this.#startBound !== kUnbounded) {
        tree.seekAfter(this.#start, this.#startBound);
      } else {
        tree.seekLeaf = tree.firstLeaf();
        tree.seekIndex = 0;
      }
    } else if (this.#started) {
      tree.seekBefore(this.#last, kExclusive);
    } else if (this.#startBound !== kUnbounded) {
      tree.seekBefore(this.#start, this.#startBound);
    } else {
      tree.seekLeaf = tree.lastLeaf();
      tree.seekIndex = tree.seekLeaf.keys.length - 1;
    }
    this.#leaf = tree.seekLeaf;
    this.#index = tree.seekIndex;
    this.#mod = mod;
  }

  #finish() {
    this.#tree = null;
    this.#leaf = null;
    this.#last = 0;
    this.#start = undefined;
    this.#end = undefined;
    return { value: undefined, done: true };
  }

  next() {
    const tree = this.#tree;
    if (tree === null) return { value: undefined, done: true };
    if (this.#mod !== tree.mod) this.#seek(tree);
    let leaf = this.#leaf;
    let index = this.#index;
    if (this.#direction === kAscending) {
      while (leaf !== null && index >= leaf.keys.length) {
        leaf = leaf.next;
        index = 0;
      }
      if (leaf === null) return this.#finish();
      this.#index = index + 1;
    } else {
      while (leaf !== null && index < 0) {
        leaf = leaf.prev;
        if (leaf !== null) index = leaf.keys.length - 1;
      }
      if (leaf === null) return this.#finish();
      this.#index = index - 1;
    }
    const key = leaf.keys[index];
    const endBound = this.#endBound;
    if (endBound !== kUnbounded) {
      let order = tree.compare(key, this.#end);
      if (this.#direction === kDescending) order = -order;
      if (order > 0 || (order === 0 && endBound === kExclusive)) {
        return this.#finish();
      }
    }
    this.#leaf = leaf;
    this.#last = key;
    this.#started = true;
    const kind = this.#kind;
    let value;
    if (kind === kKeys) {
      value = key;
    } else if (kind === kValues) {
      value = leaf.values[index];
    } else {
      value = [key, leaf.values === null ? key : leaf.values[index]];
    }
    return { value, done: false };
  }
}

setupIteratorClass(SortedIterator, 'Sorted Iterator');

function createIterator(tree, kind) {
  return new SortedIterator(tree, kind, kAscending,
                            undefined, kUnbounded, undefined, kUnbounded);
}

function createRangeIterator(tree, kind, low, high, options) {
  const { lowBound, highBound, direction } =
    parseRangeOptions(tree, low, high, options);
  if (direction === kAscending) {
    return new SortedIterator(tree, kind, direction,
                              low, lowBound, high, highBound);
  }
  return new SortedIterator(tree, kind, direction,
                            high, highBound, low, lowBound);
}

// Calls callback(value, key, structure) for each key in ascending order,
// following the same rules as the iterators.
function forEachKey(tree, structure, callback, thisArg) {
  validateFunction(callback, 'callback');
  let leaf = tree.firstLeaf();
  let index = 0;
  let mod = tree.mod;
  let last;
  for (;;) {
    if (mod !== tree.mod) {
      mod = tree.mod;
      tree.seekAfter(last, kExclusive);
      leaf = tree.seekLeaf;
      index = tree.seekIndex;
      if (leaf === null) return;
    }
    if (index >= leaf.keys.length) {
      leaf = leaf.next;
      if (leaf === null) return;
      index = 0;
      continue;
    }
    const key = leaf.keys[index];
    const value = leaf.values === null ? key : leaf.values[index];
    index++;
    last = key;
    FunctionPrototypeCall(callback, thisArg, value, key, structure);
  }
}

function inspectSorted(name, tree, depth, options, inspect) {
  if (depth < 0) return options.stylize(`[${name}]`, 'special');
  const opts = {
    ...options,
    depth: options.depth == null ? null : options.depth - 1,
  };
  const size = tree.size;
  const max = MathMin(size, options.maxArrayLength ?? 100);
  const parts = [];
  let multiline = false;
  let leaf = tree.firstLeaf();
  for (let i = 0, index = 0; i < max; i++, index++) {
    if (index === leaf.keys.length) {
      leaf = leaf.next;
      index = 0;
    }
    let part = inspect(leaf.keys[index], opts);
    if (leaf.values !== null) {
      part = `${part} => ${inspect(leaf.values[index], opts)}`;
    }
    if (StringPrototypeIncludes(part, '\n')) {
      // Indent nested multiline output under this structure.
      part = StringPrototypeReplaceAll(part, '\n', '\n  ');
      multiline = true;
    }
    ArrayPrototypePush(parts, part);
  }
  if (size > max) {
    const more = size - max;
    ArrayPrototypePush(parts, `... ${more} more item${more > 1 ? 's' : ''}`);
  }
  if (parts.length === 0) return `${name}(0) {}`;
  const line = `${name}(${size}) { ${ArrayPrototypeJoin(parts, ', ')} }`;
  if (multiline || line.length > (options.breakLength ?? 80)) {
    return `${name}(${size}) {\n  ${ArrayPrototypeJoin(parts, ',\n  ')}\n}`;
  }
  return line;
}

function createTree(options, withValues) {
  validateObject(options, 'options');
  const { compare } = options;
  if (compare !== undefined) validateFunction(compare, 'options.compare');
  return new Tree(compare === undefined ? null : compare, withValues);
}

/**
 * A map that keeps its keys sorted, in a B+tree. Adding, removing and
 * finding a key, and finding the key at an index or the index of a key, all
 * take O(log n) time.
 */
class SortedMap {
  #tree;

  /**
   * @param {Iterable<[any, any]>} [iterable] Entries to add.
   * @param {{ compare?: (a: any, b: any) => number }} [options]
   */
  constructor(iterable = undefined, options = kEmptyObject) {
    this.#tree = createTree(options, kWithValues);
    if (iterable != null) this.#tree.load(iterable);
  }

  /** @type {number} */
  get size() {
    return this.#tree.size;
  }

  /**
   * @param {any} key
   * @returns {any} The value for key, or undefined.
   */
  get(key) {
    return this.#tree.get(key);
  }

  /**
   * Adds key with value, or replaces the value of key.
   * @param {any} key
   * @param {any} value
   * @returns {SortedMap} The map.
   */
  set(key, value) {
    this.#tree.insert(key, value, 'key');
    return this;
  }

  /**
   * @param {any} key
   * @returns {boolean}
   */
  has(key) {
    return this.#tree.has(key, 'key');
  }

  /**
   * @param {any} key
   * @returns {boolean} Whether key was in the map.
   */
  delete(key) {
    return this.#tree.remove(key, 'key');
  }

  /** Removes all entries. */
  clear() {
    this.#tree.clear();
  }

  /**
   * @returns {[any, any]|undefined} The entry with the smallest key.
   */
  first() {
    const tree = this.#tree;
    if (tree.size === 0) return undefined;
    return makeEntry(tree, tree.firstLeaf(), 0);
  }

  /**
   * @returns {[any, any]|undefined} The entry with the largest key.
   */
  last() {
    const tree = this.#tree;
    if (tree.size === 0) return undefined;
    const leaf = tree.lastLeaf();
    return makeEntry(tree, leaf, leaf.keys.length - 1);
  }

  /**
   * @param {any} key
   * @returns {[any, any]|undefined} The entry with the largest key <= key.
   */
  floor(key) {
    const tree = this.#tree;
    tree.validate(key, 'key');
    tree.seekBefore(key, kInclusive);
    return makeEntry(tree, tree.seekLeaf, tree.seekIndex);
  }

  /**
   * @param {any} key
   * @returns {[any, any]|undefined} The entry with the smallest key >= key.
   */
  ceiling(key) {
    const tree = this.#tree;
    tree.validate(key, 'key');
    tree.seekAfter(key, kInclusive);
    return makeEntry(tree, tree.seekLeaf, tree.seekIndex);
  }

  /**
   * @param {any} key
   * @returns {[any, any]|undefined} The entry with the largest key < key.
   */
  lower(key) {
    const tree = this.#tree;
    tree.validate(key, 'key');
    tree.seekBefore(key, kExclusive);
    return makeEntry(tree, tree.seekLeaf, tree.seekIndex);
  }

  /**
   * @param {any} key
   * @returns {[any, any]|undefined} The entry with the smallest key > key.
   */
  higher(key) {
    const tree = this.#tree;
    tree.validate(key, 'key');
    tree.seekAfter(key, kExclusive);
    return makeEntry(tree, tree.seekLeaf, tree.seekIndex);
  }

  /**
   * @param {any} key
   * @returns {number} The number of keys that are less than key.
   */
  rank(key) {
    const tree = this.#tree;
    tree.validate(key, 'key');
    return tree.rank(key, kExclusive);
  }

  /**
   * @param {number} index A negative index counts back from the end.
   * @returns {[any, any]|undefined} The entry at index in key order.
   */
  at(index) {
    const tree = this.#tree;
    index = toIndex(index);
    if (index < 0) index += tree.size;
    if (index < 0 || index >= tree.size) return undefined;
    tree.seekIndexOf(index);
    return makeEntry(tree, tree.seekLeaf, tree.seekIndex);
  }

  /**
   * Removes the entries with keys between low and high.
   * @param {any} low The lower bound, or undefined for none.
   * @param {any} high The upper bound, or undefined for none.
   * @param {{ bounds?: '[)' | '[]' | '()' | '(]' }} [options]
   * @returns {number} The number of entries removed.
   */
  deleteBetween(low, high, options = kEmptyObject) {
    return this.#tree.removeRange(low, high, options);
  }

  /**
   * @param {Function} callback Called with (value, key, map).
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    forEachKey(this.#tree, this, callback, thisArg);
  }

  /** @returns {Iterator<any>} The keys, in ascending order. */
  keys() {
    return createIterator(this.#tree, kKeys);
  }

  /** @returns {Iterator<any>} The values, in ascending order of key. */
  values() {
    return createIterator(this.#tree, kValues);
  }

  /** @returns {Iterator<[any, any]>} The entries, in ascending order. */
  entries() {
    return createIterator(this.#tree, kEntries);
  }

  /**
   * @param {any} low The lower bound, or undefined for none.
   * @param {any} high The upper bound, or undefined for none.
   * @param {{
   *   bounds?: '[)' | '[]' | '()' | '(]',
   *   order?: 'ascending' | 'descending',
   * }} [options]
   * @returns {Iterator<any>} The keys in the range.
   */
  keysBetween(low, high, options = kEmptyObject) {
    return createRangeIterator(this.#tree, kKeys, low, high, options);
  }

  /**
   * @param {any} low
   * @param {any} high
   * @param {object} [options] As for keysBetween().
   * @returns {Iterator<any>} The values of the keys in the range.
   */
  valuesBetween(low, high, options = kEmptyObject) {
    return createRangeIterator(this.#tree, kValues, low, high, options);
  }

  /**
   * @param {any} low
   * @param {any} high
   * @param {object} [options] As for keysBetween().
   * @returns {Iterator<[any, any]>} The entries of the keys in the range.
   */
  entriesBetween(low, high, options = kEmptyObject) {
    return createRangeIterator(this.#tree, kEntries, low, high, options);
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectSorted('SortedMap', this.#tree, depth, options, inspect);
  }
}

defineMethodAlias(SortedMap, SymbolIterator, 'entries');
setToStringTag(SortedMap, 'SortedMap');

/**
 * A set that keeps its values sorted, in a B+tree.
 */
class SortedSet {
  #tree;

  /**
   * @param {Iterable<any>} [iterable] Values to add.
   * @param {{ compare?: (a: any, b: any) => number }} [options]
   */
  constructor(iterable = undefined, options = kEmptyObject) {
    this.#tree = createTree(options, kKeysOnly);
    if (iterable != null) this.#tree.load(iterable);
  }

  /** @type {number} */
  get size() {
    return this.#tree.size;
  }

  /**
   * @param {any} value
   * @returns {SortedSet} The set.
   */
  add(value) {
    this.#tree.insert(value, undefined, 'value');
    return this;
  }

  /**
   * @param {any} value
   * @returns {boolean}
   */
  has(value) {
    return this.#tree.has(value, 'value');
  }

  /**
   * @param {any} value
   * @returns {boolean} Whether value was in the set.
   */
  delete(value) {
    return this.#tree.remove(value, 'value');
  }

  /** Removes all values. */
  clear() {
    this.#tree.clear();
  }

  /** @returns {any} The smallest value, or undefined. */
  first() {
    const tree = this.#tree;
    if (tree.size === 0) return undefined;
    return tree.firstLeaf().keys[0];
  }

  /** @returns {any} The largest value, or undefined. */
  last() {
    const tree = this.#tree;
    if (tree.size === 0) return undefined;
    const keys = tree.lastLeaf().keys;
    return keys[keys.length - 1];
  }

  /**
   * @param {any} value
   * @returns {any} The largest value <= value, or undefined.
   */
  floor(value) {
    const tree = this.#tree;
    tree.validate(value, 'value');
    tree.seekBefore(value, kInclusive);
    return makeEntry(tree, tree.seekLeaf, tree.seekIndex);
  }

  /**
   * @param {any} value
   * @returns {any} The smallest value >= value, or undefined.
   */
  ceiling(value) {
    const tree = this.#tree;
    tree.validate(value, 'value');
    tree.seekAfter(value, kInclusive);
    return makeEntry(tree, tree.seekLeaf, tree.seekIndex);
  }

  /**
   * @param {any} value
   * @returns {any} The largest value < value, or undefined.
   */
  lower(value) {
    const tree = this.#tree;
    tree.validate(value, 'value');
    tree.seekBefore(value, kExclusive);
    return makeEntry(tree, tree.seekLeaf, tree.seekIndex);
  }

  /**
   * @param {any} value
   * @returns {any} The smallest value > value, or undefined.
   */
  higher(value) {
    const tree = this.#tree;
    tree.validate(value, 'value');
    tree.seekAfter(value, kExclusive);
    return makeEntry(tree, tree.seekLeaf, tree.seekIndex);
  }

  /**
   * @param {any} value
   * @returns {number} The number of values that are less than value.
   */
  rank(value) {
    const tree = this.#tree;
    tree.validate(value, 'value');
    return tree.rank(value, kExclusive);
  }

  /**
   * @param {number} index A negative index counts back from the end.
   * @returns {any} The value at index in sorted order, or undefined.
   */
  at(index) {
    const tree = this.#tree;
    index = toIndex(index);
    if (index < 0) index += tree.size;
    if (index < 0 || index >= tree.size) return undefined;
    tree.seekIndexOf(index);
    return tree.seekLeaf.keys[tree.seekIndex];
  }

  /**
   * Removes the values between low and high.
   * @param {any} low The lower bound, or undefined for none.
   * @param {any} high The upper bound, or undefined for none.
   * @param {{ bounds?: '[)' | '[]' | '()' | '(]' }} [options]
   * @returns {number} The number of values removed.
   */
  deleteBetween(low, high, options = kEmptyObject) {
    return this.#tree.removeRange(low, high, options);
  }

  /**
   * @param {Function} callback Called with (value, value, set).
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    forEachKey(this.#tree, this, callback, thisArg);
  }

  /** @returns {Iterator<any>} The values, in ascending order. */
  values() {
    return createIterator(this.#tree, kKeys);
  }

  /** @returns {Iterator<[any, any]>} [value, value] pairs. */
  entries() {
    return createIterator(this.#tree, kEntries);
  }

  /**
   * @param {any} low The lower bound, or undefined for none.
   * @param {any} high The upper bound, or undefined for none.
   * @param {{
   *   bounds?: '[)' | '[]' | '()' | '(]',
   *   order?: 'ascending' | 'descending',
   * }} [options]
   * @returns {Iterator<any>} The values in the range.
   */
  valuesBetween(low, high, options = kEmptyObject) {
    return createRangeIterator(this.#tree, kKeys, low, high, options);
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectSorted('SortedSet', this.#tree, depth, options, inspect);
  }
}

defineMethodAlias(SortedSet, 'keys', 'values');
defineMethodAlias(SortedSet, SymbolIterator, 'values');
setToStringTag(SortedSet, 'SortedSet');

module.exports = {
  SortedMap,
  SortedSet,
};
