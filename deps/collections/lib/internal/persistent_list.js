'use strict';

// PersistentList and PersistentListBuilder, which are exported by
// persistent.js.

const {
  ArrayPrototypePush,
  ArrayPrototypeSlice,
  ArrayPrototypeToSpliced,
  FunctionPrototypeCall,
  MathMax,
  MathMin,
  MathTrunc,
  NumberIsNaN,
  ObjectIs,
  SafeSet,
  SymbolIterator,
} = require('./primordials');

const {
  codes: {
    ERR_OUT_OF_RANGE,
  },
} = require('./errors');
const {
  validateFunction,
} = require('./validators');
const {
  customInspectSymbol,
} = require('./util');
const {
  allocateArray,
  defineMethodAlias,
  inspectStructure,
  kEntries,
  kKeys,
  kMaxPowerOfTwo,
  kValues,
  setToStringTag,
  setupIteratorClass,
} = require('./collections');

// ---------------------------------------------------------------------------
// The tree
//
// The items are in the leaves of a tree, in order. A leaf is an array of up to
// 32 items, and any other node has up to 32 children. All leaves are at the same
// depth. The height of a leaf is 0.
//
// In a regular node, all children except the last one hold as many items as
// they can, so the child that holds an index is found by a shift, as in the
// vector tries of Clojure. A list that is only built and appended to has no
// other nodes. Changes in the middle leave nodes that are not full, and
// their ancestors are relaxed: `sizes` holds the number of items up to and
// including each child. A shift then gives the first child that can hold the
// index, and the search goes on from there. A relaxed node can also be one that
// has become regular again.
//
// To keep the height logarithmic, each node has at least 16 items or children,
// as in a B-tree, except for the nodes at the left and right edges of the tree.
// This is where slicing cuts nodes, and where appending adds them. Joining two
// trees merges the nodes at the edges that come together, so it restores this.
//
// The last leaf is not in the tree but in the `tail` of the list, so most
// appends only copy that. When it is full, it is added to the tree. So the
// tree can be empty, and is then undefined.
//
// Nodes are never changed once a list has them. A builder keeps track of the
// nodes that only it has.

const kBits = 5;
const kWidth = 1 << kBits;
const kMask = kWidth - 1;
const kMinWidth = kWidth / 2;

class Node {
  constructor(children, size, sizes) {
    this.children = children;
    this.size = size;
    this.sizes = sizes; // undefined for a regular node
  }
}

function sizeOf(node, height) {
  return height === 0 ? node.length : node.size;
}

function createNode(children, height) {
  const capacity = 2 ** (kBits * height); // of a child
  const last = children.length - 1;
  let size = 0;
  let regular = true;
  for (let i = 0; i < last; i++) {
    const childSize = sizeOf(children[i], height - 1);
    size += childSize;
    if (childSize !== capacity) regular = false;
  }
  size += sizeOf(children[last], height - 1);
  let sizes;
  if (!regular) {
    sizes = [];
    let sum = 0;
    for (let i = 0; i <= last; i++) {
      sum += sizeOf(children[i], height - 1);
      ArrayPrototypePush(sizes, sum);
    }
  }
  return new Node(children, size, sizes);
}

// The items of a leaf, or the children of another node.
function partsOf(node, height) {
  return height === 0 ? node : node.children;
}

function fromParts(parts, height) {
  return height === 0 ? parts : createNode(parts, height);
}

// The position of the child of a node that holds an index.
function childPosition(node, height, index) {
  // A tree of relaxed nodes can be higher than 6, which 32 bits can't be
  // shifted by. An index is less than 2 ** 30.
  let i = height > 6 ? 0 : index >>> (kBits * height);
  const sizes = node.sizes;
  if (sizes !== undefined) {
    while (sizes[i] <= index) i++;
  }
  return i;
}

// The index of the first item of a child in its parent.
function childStart(node, height, i) {
  if (i === 0) return 0;
  return node.sizes === undefined ? i * 2 ** (kBits * height) : node.sizes[i - 1];
}

// findLeaf() returns the leaf that holds an index, and sets this to the
// position of the index in the leaf.
let leafOffset = 0;

function findLeaf(node, height, index) {
  while (height > 0) {
    const sizes = node.sizes;
    if (sizes === undefined) {
      if (height < 7) {
        const shift = kBits * height;
        node = node.children[index >>> shift];
        index &= (1 << shift) - 1;
      } else {
        node = node.children[0]; // It is the only one.
      }
    } else {
      const i = childPosition(node, height, index);
      if (i > 0) index -= sizes[i - 1];
      node = node.children[i];
    }
    height--;
  }
  leafOffset = index;
  return node;
}

function withPart(array, i, value) {
  const copy = ArrayPrototypeSlice(array);
  copy[i] = value;
  return copy;
}

// Replaces the leaf that holds an index by one with `added` more items.
function replaceLeaf(node, height, index, leaf, added) {
  if (height === 0) return leaf;
  const i = childPosition(node, height, index);
  const child = replaceLeaf(node.children[i], height - 1,
                            index - childStart(node, height, i), leaf, added);
  const children = withPart(node.children, i, child);
  if (added === 0) return new Node(children, node.size, node.sizes);
  if (node.sizes === undefined) return createNode(children, height);
  // This does not read the other children, which are often not in the cache.
  const sizes = ArrayPrototypeSlice(node.sizes);
  for (let j = i; j < sizes.length; j++) sizes[j] += added;
  return new Node(children, node.size + added, sizes);
}

// A node with a single leaf.
function wrap(node, from, to) {
  for (let height = from + 1; height <= to; height++) {
    node = createNode([node], height);
  }
  return node;
}

// Adds a leaf after the last one. Returns undefined when there is no room.
function appendLeaf(node, height, leaf) {
  if (height === 0) return undefined;
  const { children } = node;
  const last = children.length - 1;
  const child = appendLeaf(children[last], height - 1, leaf);
  if (child !== undefined) {
    return createNode(withPart(children, last, child), height);
  }
  if (children.length === kWidth) return undefined;
  const copy = ArrayPrototypeSlice(children);
  ArrayPrototypePush(copy, wrap(leaf, 0, height - 1));
  return createNode(copy, height);
}

// Removes the last leaf. Returns undefined when it was the only one.
function removeLastLeaf(node, height) {
  if (height === 0) return undefined;
  const { children } = node;
  const last = children.length - 1;
  const child = removeLastLeaf(children[last], height - 1);
  if (child !== undefined) {
    return createNode(withPart(children, last, child), height);
  }
  if (last === 0) return undefined;
  return createNode(ArrayPrototypeSlice(children, 0, last), height);
}

// Returns the items from start to end, which must not be the same.
function sliceNode(node, height, start, end) {
  if (start === 0 && end === sizeOf(node, height)) return node;
  if (height === 0) return ArrayPrototypeSlice(node, start, end);
  const { children } = node;
  const first = childPosition(node, height, start);
  const last = childPosition(node, height, end - 1);
  const parts = ArrayPrototypeSlice(children, first, last + 1);
  const lastStart = childStart(node, height, last);
  const firstStart = childStart(node, height, first);
  const firstEnd = first === last ?
    end : firstStart + sizeOf(children[first], height - 1);
  parts[0] =
    sliceNode(children[first], height - 1, start - firstStart,
              firstEnd - firstStart);
  if (first !== last) {
    parts[last - first] =
      sliceNode(children[last], height - 1, 0, end - lastStart);
  }
  return createNode(parts, height);
}

// Makes one or two nodes of up to 64 parts. Two nodes have at least 16 each.
function divide(parts, height) {
  if (parts.length <= kWidth) return [fromParts(parts, height)];
  const middle = parts.length >>> 1;
  return [
    fromParts(ArrayPrototypeSlice(parts, 0, middle), height),
    fromParts(ArrayPrototypeSlice(parts, middle), height),
  ];
}

function pushAll(array, items, start, end) {
  for (let i = start; i < end; i++) ArrayPrototypePush(array, items[i]);
}

// Joins two trees of the same height, into one or two nodes of that height. If
// there are two, both have at least 16 parts.
function joinNodes(left, right, height) {
  const leftParts = partsOf(left, height);
  const rightParts = partsOf(right, height);
  let leftEnd = leftParts.length;
  let rightStart = 0;
  let middle = [];
  if (height === 0) {
    if (leftEnd >= kMinWidth && rightParts.length >= kMinWidth) {
      return [left, right];
    }
  } else {
    middle = joinNodes(leftParts[--leftEnd], rightParts[rightStart++],
                       height - 1);
    if (middle.length === 1 &&
        partsOf(middle[0], height - 1).length < kMinWidth) {
      // Join it with one of its siblings. It is not enough to merge their
      // parts, because if it only has one, that can be too small as well.
      if (leftEnd > 0) {
        middle = joinNodes(leftParts[--leftEnd], middle[0], height - 1);
      } else if (rightStart < rightParts.length) {
        middle = joinNodes(middle[0], rightParts[rightStart++], height - 1);
      }
    }
  }
  const parts = ArrayPrototypeSlice(leftParts, 0, leftEnd);
  pushAll(parts, middle, 0, middle.length);
  pushAll(parts, rightParts, rightStart, rightParts.length);
  return divide(parts, height);
}

// ---------------------------------------------------------------------------
// Lists

// Set by the static blocks below.
let createList;
let stateOf;
let createBuilder;

// The parts of a list or a builder.
class State {
  constructor(root, height, tail, size) {
    this.root = root;
    this.height = height;
    this.tail = tail;
    this.size = size;
  }
}

const kEmptyTail = [];
const kEmptyState = new State(undefined, 0, kEmptyTail, 0);

function checkSize(size) {
  if (size > kMaxPowerOfTwo) {
    throw new ERR_OUT_OF_RANGE('size', `<= ${kMaxPowerOfTwo}`, size);
  }
}

// Joins one or two nodes to a tree that is no higher than needed: the root has
// more than one child, and at least one that is not at an edge or is not small.
function setRoot(state, nodes, height) {
  for (;;) {
    if (nodes.length === 2) {
      nodes = [createNode(nodes, ++height)];
      break;
    }
    if (height === 0) break;
    const { children } = nodes[0];
    if (children.length === 1) {
      nodes = children;
    } else if (children.length === 2 &&
               partsOf(children[0], height - 1).length +
               partsOf(children[1], height - 1).length <= kWidth) {
      nodes = joinNodes(children[0], children[1], height - 1);
    } else {
      break;
    }
    height--;
  }
  state.root = nodes[0];
  state.height = height;
}

// Adds a leaf to the tree.
function addLeaf(state, leaf) {
  const { root, height } = state;
  if (root === undefined) {
    state.root = leaf;
    return;
  }
  const appended = appendLeaf(root, height, leaf);
  if (appended !== undefined) {
    state.root = appended;
  } else {
    state.root = createNode([root, wrap(leaf, 0, height)], height + 1);
    state.height = height + 1;
  }
}

// Moves the last leaf of the tree to the tail, which is empty.
function takeTail(state) {
  const { root, height } = state;
  if (root === undefined) {
    state.tail = kEmptyTail;
    return;
  }
  state.tail = findLeaf(root, height, sizeOf(root, height) - 1);
  const rest = removeLastLeaf(root, height);
  if (rest === undefined) {
    state.root = undefined;
    state.height = 0;
  } else {
    setRoot(state, [rest], height);
  }
}

function pushTo(state, value) {
  checkSize(state.size + 1);
  let tail = state.tail;
  let { root, height } = state;
  if (tail.length === kWidth) {
    const next = new State(root, height, tail, state.size);
    addLeaf(next, tail);
    root = next.root;
    height = next.height;
    tail = [value];
  } else {
    tail = ArrayPrototypeSlice(tail);
    ArrayPrototypePush(tail, value);
  }
  return new State(root, height, tail, state.size + 1);
}

function setIn(state, index, value) {
  const { root, height, tail, size } = state;
  const treeSize = size - tail.length;
  if (index >= treeSize) {
    index -= treeSize;
    if (ObjectIs(tail[index], value)) return state;
    return new State(root, height, withPart(tail, index, value), size);
  }
  const leaf = findLeaf(root, height, index);
  if (ObjectIs(leaf[leafOffset], value)) return state;
  const copy = withPart(leaf, leafOffset, value);
  return new State(replaceLeaf(root, height, index, copy, 0), height, tail, size);
}

function sliceState(state, start, end) {
  const { root, height, tail, size } = state;
  if (start === 0 && end === size) return state;
  if (start >= end) return kEmptyState;
  const treeSize = size - tail.length;
  const result = new State(undefined, 0, kEmptyTail, end - start);
  if (start < treeSize) {
    const node = sliceNode(root, height, start, MathMin(end, treeSize));
    setRoot(result, [node], height);
  }
  if (end > treeSize) {
    result.tail =
      sliceNode(tail, 0, MathMax(start - treeSize, 0), end - treeSize);
  } else {
    takeTail(result);
  }
  return result;
}

function concatStates(left, right) {
  if (left.size === 0) return right;
  if (right.size === 0) return left;
  const size = left.size + right.size;
  checkSize(size);
  const result = new State(left.root, left.height, left.tail, size);
  if (right.root === undefined) {
    // Fill up the last leaf, so that appending keeps the nodes regular.
    const items = right.tail;
    const tail = ArrayPrototypeSlice(left.tail);
    const count = MathMin(kWidth - tail.length, items.length);
    pushAll(tail, items, 0, count);
    if (count < items.length) {
      addLeaf(result, tail);
      result.tail = ArrayPrototypeSlice(items, count);
    } else {
      result.tail = tail;
    }
    return result;
  }
  addLeaf(result, left.tail);
  const height = MathMax(result.height, right.height);
  setRoot(result, joinNodes(wrap(result.root, result.height, height),
                            wrap(right.root, right.height, height), height),
          height);
  result.tail = right.tail;
  return result;
}

// Stores the items of an array in a tree of regular nodes.
function stateFrom(items) {
  const size = items.length;
  if (size === 0) return kEmptyState;
  checkSize(size);
  const tailStart = (size - 1) & ~kMask;
  const tail = ArrayPrototypeSlice(items, tailStart);
  if (tailStart === 0) return new State(undefined, 0, tail, size);
  let nodes = [];
  for (let i = 0; i < tailStart; i += kWidth) {
    ArrayPrototypePush(nodes, ArrayPrototypeSlice(items, i, i + kWidth));
  }
  let height = 0;
  while (nodes.length > 1) {
    height++;
    const parents = [];
    for (let i = 0; i < nodes.length; i += kWidth) {
      ArrayPrototypePush(
        parents,
        createNode(ArrayPrototypeSlice(nodes, i, i + kWidth), height));
    }
    nodes = parents;
  }
  return new State(nodes[0], height, tail, size);
}

function stateFromIterable(iterable) {
  const state = stateOf(iterable);
  if (state !== undefined) return state;
  // An array of boxed values. See allocateArray().
  const items = allocateArray(1);
  let size = 0;
  for (const item of iterable) items[size++] = item;
  if (size === 0) return kEmptyState;
  return stateFrom(items);
}

function spliceState(state, start, deleteCount, items) {
  const added = items.length - deleteCount;
  if (deleteCount === 0 && added === 0) return state;
  const { root, height, tail, size } = state;
  checkSize(size + added);
  // Most changes are small, and stay in a leaf.
  const treeSize = size - tail.length;
  if (start >= treeSize) {
    const length = tail.length + added;
    if (length > 0 && length <= kWidth) {
      const leaf = ArrayPrototypeToSpliced(tail, start - treeSize, deleteCount,
                                           ...items);
      return new State(root, height, leaf, size + added);
    }
  } else {
    const leaf = findLeaf(root, height, start);
    const length = leaf.length + added;
    if (leafOffset + deleteCount <= leaf.length &&
        length >= kMinWidth && length <= kWidth) {
      const replacement =
        ArrayPrototypeToSpliced(leaf, leafOffset, deleteCount, ...items);
      return new State(replaceLeaf(root, height, start, replacement, added),
                       height, tail, size + added);
    }
  }
  return concatStates(
    concatStates(sliceState(state, 0, start), stateFrom(items)),
    sliceState(state, start + deleteCount, size));
}

function itemAt(state, index) {
  const { tail, size } = state;
  const treeSize = size - tail.length;
  if (index >= treeSize) return tail[index - treeSize];
  const leaf = findLeaf(state.root, state.height, index);
  return leaf[leafOffset];
}

function forEachLeaf(node, height, callback) {
  if (height === 0) {
    callback(node);
    return;
  }
  const { children } = node;
  for (let i = 0; i < children.length; i++) {
    forEachLeaf(children[i], height - 1, callback);
  }
}

function toArray(state) {
  const array = allocateArray(state.size);
  let i = 0;
  const add = (leaf) => {
    for (let j = 0; j < leaf.length; j++) array[i++] = leaf[j];
  };
  if (state.root !== undefined) forEachLeaf(state.root, state.height, add);
  add(state.tail);
  return array;
}

function inspectList(name, state, depth, options, inspect) {
  // Do not convert a large list to show its first items.
  const max = MathMax(options.maxArrayLength ?? 100, 0);
  const shown = depth < 0 || max >= state.size ?
    state : sliceState(state, 0, max + 1);
  const array = depth < 0 ? [] : toArray(shown);
  // The array then ends with '... n more items', which depends on its length.
  if (shown !== state) array.length = state.size;
  return inspectStructure(name, state.size, array, depth, options, inspect);
}

// Converts an index the way Array.prototype.at() does.
function toIndex(index) {
  if (typeof index === 'number' && MathTrunc(index) === index) return index;
  index = +index;
  return NumberIsNaN(index) ? 0 : MathTrunc(index);
}

// Converts the start or end of a range the way Array.prototype.slice() does.
function toPosition(index, size) {
  index = toIndex(index);
  return index < 0 ? MathMax(index + size, 0) : MathMin(index, size);
}

function toItemIndex(index, size) {
  const position = toIndex(index);
  const i = position < 0 ? position + size : position;
  if (!(i >= 0 && i < size)) {
    throw new ERR_OUT_OF_RANGE('index', `>= ${-size} && < ${size}`, index);
  }
  return i;
}

function spliceWith(state, count, start, deleteCount, items) {
  const { size } = state;
  start = toPosition(start, size);
  // As for an array, everything is deleted if there is no deleteCount.
  if (count === 0) {
    deleteCount = 0;
  } else if (count === 1) {
    deleteCount = size - start;
  } else {
    deleteCount = MathMin(MathMax(toIndex(deleteCount), 0), size - start);
  }
  return spliceState(state, start, deleteCount, items);
}

class ListIterator {
  #state;
  #kind = 0;
  #index = 0;
  #leaf = kEmptyTail;
  #offset = 0;

  constructor(state, kind) {
    this.#state = state;
    this.#kind = kind;
  }

  next() {
    const state = this.#state;
    const index = this.#index;
    if (index >= state.size) {
      this.#leaf = kEmptyTail;
      return { value: undefined, done: true };
    }
    if (this.#offset === this.#leaf.length) {
      this.#offset = 0;
      this.#leaf = index >= state.size - state.tail.length ?
        state.tail : findLeaf(state.root, state.height, index);
    }
    const item = this.#leaf[this.#offset++];
    this.#index = index + 1;
    switch (this.#kind) {
      case kKeys: return { value: index, done: false };
      case kValues: return { value: item, done: false };
      default: return { value: [index, item], done: false };
    }
  }
}

setupIteratorClass(ListIterator, 'PersistentList Iterator');

/**
 * An immutable list. Methods that change a list return a new one, which shares
 * most of its structure with the original.
 */
class PersistentList {
  #state = kEmptyState;

  /**
   * @param {Iterable<any>} [items]
   */
  constructor(items) {
    if (items != null) this.#state = stateFromIterable(items);
  }

  /**
   * @param {Iterable<any>} items
   * @returns {PersistentList}
   */
  static from(items) {
    return new PersistentList(items);
  }

  #with(state) {
    return state === this.#state ? this : createList(state);
  }

  /** @type {number} */
  get size() {
    return this.#state.size;
  }

  /**
   * @param {number} index A negative index counts back from the end.
   * @returns {any} The item at index, or undefined when it is out of range.
   */
  at(index) {
    index = toIndex(index);
    const state = this.#state;
    if (index < 0) index += state.size;
    if (index < 0 || index >= state.size) return undefined;
    return itemAt(state, index);
  }

  /**
   * Returns a list in which the item at index is value.
   * @param {number} index A negative index counts back from the end.
   * @param {any} value
   * @returns {PersistentList} this, if the item is already value.
   */
  set(index, value) {
    const state = this.#state;
    return this.#with(setIn(state, toItemIndex(index, state.size), value));
  }

  /**
   * Returns a list with value added at the end.
   * @param {any} value
   * @returns {PersistentList}
   */
  push(value) {
    return createList(pushTo(this.#state, value));
  }

  /**
   * Returns a list in which deleteCount items from start are replaced by
   * items. The arguments are the same as for Array.prototype.toSpliced().
   * @param {number} start
   * @param {number} [deleteCount]
   * @param {...any} items
   * @returns {PersistentList} this, if nothing is deleted or inserted.
   */
  splice(start, deleteCount, ...items) {
    return this.#with(
      spliceWith(this.#state, arguments.length, start, deleteCount, items));
  }

  /**
   * Returns a list with the items from start up to but not including end. The
   * arguments are the same as for Array.prototype.slice().
   * @param {number} [start]
   * @param {number} [end]
   * @returns {PersistentList} this, if it has the same items.
   */
  slice(start = 0, end = this.#state.size) {
    const state = this.#state;
    return this.#with(sliceState(state, toPosition(start, state.size),
                                 toPosition(end, state.size)));
  }

  /**
   * Returns a list with the items of an iterable added at the end. When it is
   * a PersistentList, the result shares the structure of both.
   * @param {Iterable<any>} items
   * @returns {PersistentList} this, if there are no items.
   */
  concat(items) {
    return this.#with(concatStates(this.#state, stateFromIterable(items)));
  }

  /**
   * Returns a builder that starts with the items of this list.
   * @returns {PersistentListBuilder}
   */
  asMutable() {
    return createBuilder(this.#state, this);
  }

  /**
   * Calls fn with a builder that starts with the items of this list, and
   * returns the list that it builds.
   * @param {(builder: PersistentListBuilder) => void} fn
   * @returns {PersistentList} this, if fn changed nothing.
   */
  withMutations(fn) {
    validateFunction(fn, 'fn');
    const builder = this.asMutable();
    fn(builder);
    return builder.freeze();
  }

  /** @returns {any[]} */
  toArray() {
    return toArray(this.#state);
  }

  /**
   * Calls callback(item, index, list) for each item.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    const { root, height, tail } = this.#state;
    let index = 0;
    const visit = (leaf) => {
      for (let i = 0; i < leaf.length; i++) {
        FunctionPrototypeCall(callback, thisArg, leaf[i], index++, this);
      }
    };
    if (root !== undefined) forEachLeaf(root, height, visit);
    visit(tail);
  }

  /** @returns {Iterator<number>} The indices. */
  keys() {
    return new ListIterator(this.#state, kKeys);
  }

  /** @returns {Iterator<any>} The items. */
  values() {
    return new ListIterator(this.#state, kValues);
  }

  /** @returns {Iterator<[number, any]>} The [index, item] pairs. */
  entries() {
    return new ListIterator(this.#state, kEntries);
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectList('PersistentList', this.#state, depth, options, inspect);
  }

  static {
    createList = (state) => {
      const list = new PersistentList();
      list.#state = state;
      return list;
    };
    // Returns undefined for anything else than a PersistentList.
    stateOf = (value) =>
      (typeof value === 'object' && value !== null && #state in value ?
        value.#state : undefined);
  }
}

defineMethodAlias(PersistentList, SymbolIterator, 'values');
setToStringTag(PersistentList, 'PersistentList');

/**
 * A mutable list that builds a PersistentList. It changes the nodes that it has
 * created in place.
 */
class PersistentListBuilder {
  // #ownsState is whether #state and its tail are in no list.
  #state = kEmptyState;
  #ownsState = false;
  // Nodes of the tree that are in no list, so they can be changed.
  #owned = new SafeSet();
  // The list with these items, while the builder is unchanged.
  #source = undefined;

  /** @type {number} */
  get size() {
    return this.#state.size;
  }

  /**
   * @param {number} index A negative index counts back from the end.
   * @returns {any} The item at index, or undefined when it is out of range.
   */
  at(index) {
    index = toIndex(index);
    const state = this.#state;
    if (index < 0) index += state.size;
    if (index < 0 || index >= state.size) return undefined;
    return itemAt(state, index);
  }

  #own() {
    this.#source = undefined;
    if (this.#ownsState) return this.#state;
    const { root, height, tail, size } = this.#state;
    this.#ownsState = true;
    this.#state = new State(root, height, ArrayPrototypeSlice(tail), size);
    return this.#state;
  }

  #setInTree(node, height, index, value) {
    const owned = this.#owned;
    if (height === 0) {
      if (!owned.has(node)) {
        node = ArrayPrototypeSlice(node);
        owned.add(node);
      }
      node[index] = value;
      return node;
    }
    const i = childPosition(node, height, index);
    const child = node.children[i];
    const changed = this.#setInTree(
      child, height - 1, index - childStart(node, height, i), value);
    if (changed === child) return node;
    if (!owned.has(node)) {
      node = new Node(ArrayPrototypeSlice(node.children), node.size, node.sizes);
      owned.add(node);
    }
    node.children[i] = changed;
    return node;
  }

  /**
   * @param {number} index A negative index counts back from the end.
   * @param {any} value
   * @returns {PersistentListBuilder} this
   */
  set(index, value) {
    index = toItemIndex(index, this.#state.size);
    if (ObjectIs(itemAt(this.#state, index), value)) return this;
    const state = this.#own();
    const treeSize = state.size - state.tail.length;
    if (index >= treeSize) {
      state.tail[index - treeSize] = value;
    } else {
      state.root = this.#setInTree(state.root, state.height, index, value);
    }
    return this;
  }

  /**
   * Adds value at the end.
   * @param {any} value
   * @returns {PersistentListBuilder} this
   */
  push(value) {
    checkSize(this.#state.size + 1);
    const state = this.#own();
    if (state.tail.length === kWidth) {
      addLeaf(state, state.tail);
      state.tail = [];
    }
    ArrayPrototypePush(state.tail, value);
    state.size++;
    return this;
  }

  /**
   * Replaces deleteCount items from start by items. The arguments are the same
   * as for Array.prototype.splice().
   * @param {number} start
   * @param {number} [deleteCount]
   * @param {...any} items
   * @returns {PersistentListBuilder} this
   */
  splice(start, deleteCount, ...items) {
    const state =
      spliceWith(this.#state, arguments.length, start, deleteCount, items);
    if (state !== this.#state) {
      // The tail can be a leaf of a list, so it is copied before it is changed.
      // The nodes in #owned are still in no list.
      this.#state = state;
      this.#ownsState = false;
      this.#source = undefined;
    }
    return this;
  }

  /**
   * Returns a PersistentList with the items of the builder. The builder can
   * still be used, and later changes don't affect the returned list.
   * @returns {PersistentList}
   */
  freeze() {
    if (this.#source === undefined) {
      this.#source = createList(this.#state);
      // The nodes created so far now belong to the list.
      this.#ownsState = false;
      this.#owned = new SafeSet();
    }
    return this.#source;
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectList('PersistentListBuilder', this.#state, depth, options,
                       inspect);
  }

  static {
    createBuilder = (state, source) => {
      const builder = new PersistentListBuilder();
      builder.#state = state;
      builder.#source = source;
      return builder;
    };
  }
}

setToStringTag(PersistentListBuilder, 'PersistentListBuilder');

module.exports = {
  PersistentList,
  PersistentListBuilder,
};
