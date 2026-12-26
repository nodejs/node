'use strict';

const {
  ArrayIsArray,
  ArrayPrototypeMap,
  ArrayPrototypePush,
  ArrayPrototypeSlice,
  ArrayPrototypeSort,
  Float64Array,
  FunctionPrototypeCall,
  Int32Array,
  NumberIsNaN,
  SafeMap,
  SymbolIterator,
  TypedArrayPrototypeSet,
  TypedArrayPrototypeSort,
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
  customInspectSymbol,
  kEmptyObject,
} = require('./internal/util');
const {
  allocateArray,
  defineMethodAlias,
  kEntries,
  kKeys,
  kMaxPowerOfTwo,
  kValues,
  setToStringTag,
  setupIteratorClass,
} = require('./internal/collections');

// The heaps are implicit 4-ary heaps: the children of the item at index i are
// at indices 4i + 1 to 4i + 4, and its parent is at (i - 1) >> 2. A 4-ary
// heap is shallower than a binary heap, and the children of an item are
// adjacent in memory, which makes pop() faster. See benchmark/collections.
const kShift = 2;
// Typed arrays of up to 64 bytes are allocated on the JavaScript heap; larger
// ones need a separate backing store, which takes about 50 times as long to
// allocate. So the queues start with 8 slots.
const kInitialCapacity = 8;
// The most elements V8 allows in an array.
const kMaxArrayLength = 2 ** 27;
// Keeps the modification counters small integers.
const kVersionMask = 0x3fffffff;

function inspectStructure(name, size, array, depth, options, inspect) {
  if (depth < 0) return options.stylize(`[${name}]`, 'special');
  const opts = {
    ...options,
    depth: options.depth == null ? null : options.depth - 1,
  };
  return `${name}(${size}) ${inspect(array, opts)}`;
}


// The natural order of the default comparator: numbers and bigints compare
// numerically with each other and come before all strings, and strings
// compare by UTF-16 code units, as with the < operator. NaN is not accepted.
function defaultCompare(a, b) {
  if (typeof a === 'string') {
    if (typeof b !== 'string') return 1;
  } else if (typeof b === 'string') {
    return -1;
  }
  return a < b ? -1 : (b < a ? 1 : 0);
}

// Whether a comes before b in the natural order. This is
// defaultCompare(a, b) < 0, but small enough to inline at every comparison in
// the natural-order sifting functions below.
function naturalLess(a, b) {
  if (typeof a === 'string') return typeof b === 'string' && a < b;
  return typeof b === 'string' || a < b;
}

function validateNaturalValue(value) {
  const type = typeof value;
  if (type === 'number') {
    if (NumberIsNaN(value)) {
      throw new ERR_INVALID_ARG_VALUE('value', value, 'must not be NaN');
    }
  } else if (type !== 'string' && type !== 'bigint') {
    throw new ERR_INVALID_ARG_TYPE('value', ['number', 'bigint', 'string'],
                                   value);
  }
}

function validatePriority(value, name) {
  if (typeof value !== 'number') {
    throw new ERR_INVALID_ARG_TYPE(name, 'number', value);
  }
  if (NumberIsNaN(value)) {
    throw new ERR_INVALID_ARG_VALUE(name, value, 'must not be NaN');
  }
}

function validateOrder(options) {
  validateObject(options, 'options');
  const { order = 'ascending' } = options;
  validateOneOf(order, 'options.order', ['ascending', 'descending']);
  return order === 'ascending' ? 1 : -1;
}

function grownCapacity(capacity, name) {
  if (capacity >= kMaxPowerOfTwo) {
    throw new ERR_INVALID_STATE(`The ${name} is full`);
  }
  return capacity * 2;
}

// Sifting moves a hole instead of swapping items.
//
// When an item has all four children, sifting down picks the first child
// with the smallest value without branching on the comparisons: the
// comparisons depend on the data, so a branch on each of them is
// mispredicted about half the time. The pairs (0, 1) and (2, 3) are reduced
// first, then the two winners; ties go to the lower index, as in a plain
// scan.

// Only for arrays that are discarded when compare() throws, because an item is
// missing from the array until the end.
function siftDown(heap, size, index, value, compare) {
  for (;;) {
    const first = (index << kShift) + 1;
    if (first >= size) break;
    let best;
    if (first + 3 < size) {
      const a = first + (compare(heap[first + 1], heap[first]) < 0);
      const b = first + 2 + (compare(heap[first + 3], heap[first + 2]) < 0);
      best = a + ((b - a) & -(compare(heap[b], heap[a]) < 0));
    } else {
      best = lastChildren(heap, first, size, compare);
    }
    const bestValue = heap[best];
    if (compare(bestValue, value) >= 0) break;
    heap[index] = bestValue;
    index = best;
  }
  heap[index] = value;
}

// The first child with the smallest value, for an item with fewer than four
// children.
function lastChildren(heap, first, size, compare) {
  let best = first;
  if (first + 1 < size) {
    // Read before compare() is called, as it could remove them.
    let bestValue = heap[first];
    const v1 = heap[first + 1];
    const v2 = first + 2 < size ? heap[first + 2] : undefined;
    if (compare(v1, bestValue) < 0) {
      best = first + 1;
      bestValue = v1;
    }
    if (first + 2 < size && compare(v2, bestValue) < 0) best = first + 2;
  }
  return best;
}

// Whether the item at index a comes before the item at index b in a queue that
// keeps equal items in order, when order is what compare() returned for them.
// An order that is neither negative nor positive, such as NaN, means equal, as
// for Array.prototype.sort(). The comparisons are combined with | because
// whether there is a tie is easier to predict than which item comes first.
function comesBefore(order, sequence, a, b) {
  if (((order < 0) | (order > 0)) === 0) return sequence[a] < sequence[b];
  return order < 0;
}

// siftDown() for a queue that keeps equal items in order.
function siftDownFifo(heap, sequence, size, index, compare) {
  const value = heap[index];
  const number = sequence[index];
  for (;;) {
    const first = (index << kShift) + 1;
    if (first >= size) break;
    let best;
    if (first + 3 < size) {
      const a = first + comesBefore(compare(heap[first + 1], heap[first]),
                                    sequence, first + 1, first);
      const b = first + 2 +
        comesBefore(compare(heap[first + 3], heap[first + 2]),
                    sequence, first + 3, first + 2);
      best = a + ((b - a) & -comesBefore(compare(heap[b], heap[a]),
                                         sequence, b, a));
    } else {
      best = lastChildrenFifo(heap, sequence, first, size, compare);
    }
    const bestValue = heap[best];
    const order = compare(bestValue, value);
    if (order > 0 || (!(order < 0) && sequence[best] > number)) break;
    heap[index] = bestValue;
    sequence[index] = sequence[best];
    index = best;
  }
  heap[index] = value;
  sequence[index] = number;
}

// lastChildren() for a queue that keeps equal items in order.
function lastChildrenFifo(heap, sequence, first, size, compare) {
  // Read before compare() is called, as it could remove them.
  const v0 = heap[first];
  const v1 = first + 1 < size ? heap[first + 1] : undefined;
  const v2 = first + 2 < size ? heap[first + 2] : undefined;
  let best = first;
  let bestValue = v0;
  if (first + 1 < size &&
      comesBefore(compare(v1, bestValue), sequence, first + 1, best)) {
    best = first + 1;
    bestValue = v1;
  }
  if (first + 2 < size &&
      comesBefore(compare(v2, bestValue), sequence, first + 2, best)) {
    best = first + 2;
  }
  return best;
}

// The natural order needs no comparator, and its comparisons can't throw or
// run user code, since the values are validated to be numbers, bigints, or
// strings.
function siftUpNatural(heap, index, value) {
  while (index > 0) {
    const parent = (index - 1) >> kShift;
    const parentValue = heap[parent];
    if (!naturalLess(value, parentValue)) break;
    heap[index] = parentValue;
    index = parent;
  }
  heap[index] = value;
}

function siftDownNatural(heap, size, index, value) {
  for (;;) {
    const first = (index << kShift) + 1;
    if (first >= size) break;
    let best;
    if (first + 3 < size) {
      const a = first + naturalLess(heap[first + 1], heap[first]);
      const b = first + 2 + naturalLess(heap[first + 3], heap[first + 2]);
      best = a + ((b - a) & -naturalLess(heap[b], heap[a]));
    } else {
      best = lastChildren(heap, first, size, defaultCompare);
    }
    const bestValue = heap[best];
    if (!naturalLess(bestValue, value)) break;
    heap[index] = bestValue;
    index = best;
  }
  heap[index] = value;
}

function siftUpFloat64(heap, index, value) {
  while (index > 0) {
    const parent = (index - 1) >> kShift;
    const parentValue = heap[parent];
    if (value >= parentValue) break;
    heap[index] = parentValue;
    index = parent;
  }
  heap[index] = value;
}

function siftDownFloat64(heap, size, index, value) {
  for (;;) {
    const first = (index << kShift) + 1;
    if (first >= size) break;
    const best = first + 3 < size ?
      smallestOfFour(heap, first) : smallestChild(heap, first, size);
    const bestValue = heap[best];
    if (bestValue >= value) break;
    heap[index] = bestValue;
    index = best;
  }
  heap[index] = value;
}

// The index of the first smallest of heap[first] to heap[first + 3].
function smallestOfFour(heap, first) {
  const a = first + (heap[first + 1] < heap[first]);
  const b = first + 2 + (heap[first + 3] < heap[first + 2]);
  return a + ((b - a) & -(heap[b] < heap[a]));
}

// The index of the first smallest of heap[first] to heap[size - 1].
function smallestChild(heap, first, size) {
  let best = first;
  let bestValue = heap[first];
  for (let child = first + 1; child < size; child++) {
    const childValue = heap[child];
    if (childValue < bestValue) {
      best = child;
      bestValue = childValue;
    }
  }
  return best;
}

// Iteration. A heap has no order that an iterator could follow while the heap
// changes: removing the first item moves another item from the end to the
// front. So values(), keys(), entries() and forEach() visit the items in an
// unspecified order (the order of the internal array), and they throw
// ERR_INVALID_STATE when the queue is modified before they are done. Once an
// iterator has returned done, it stays done. drain() iterates in priority
// order by removing items, and is live like a Map iterator: items added
// before it is done are visited in priority order.
// Accessors for the private state of each class, set in their static blocks.
let priorityQueueState;
let float64PriorityQueueState;
let indexedPriorityQueueState;

class HeapIterator {
  #queue;
  #state;
  #kind = 0;
  #version = 0;
  #index = 0;

  constructor(queue, state, kind) {
    this.#queue = queue;
    this.#state = state;
    this.#kind = kind;
    this.#version = state.version(queue);
  }

  next() {
    const queue = this.#queue;
    if (queue === undefined) {
      return { value: undefined, done: true };
    }
    const state = this.#state;
    if (state.version(queue) !== this.#version) {
      throw new ERR_INVALID_STATE(
        `The ${state.name} was modified during iteration`);
    }
    const index = this.#index;
    if (index >= state.size(queue)) {
      this.#queue = undefined;
      return { value: undefined, done: true };
    }
    this.#index = index + 1;
    let value;
    if (this.#kind === kValues) {
      value = state.value(queue, index);
    } else if (this.#kind === kKeys) {
      value = state.key(queue, index);
    } else {
      value = [state.key(queue, index), state.value(queue, index)];
    }
    return { value, done: false };
  }
}

setupIteratorClass(HeapIterator, 'PriorityQueue Iterator');

class HeapDrainIterator {
  #queue;
  #state;

  constructor(queue, state) {
    this.#queue = queue;
    this.#state = state;
  }

  next() {
    const queue = this.#queue;
    if (queue === undefined) {
      return { value: undefined, done: true };
    }
    if (this.#state.size(queue) === 0) {
      this.#queue = undefined;
      return { value: undefined, done: true };
    }
    return { value: this.#state.drain(queue), done: false };
  }
}

setupIteratorClass(HeapDrainIterator, 'PriorityQueue Drain Iterator');

function forEachItem(queue, state, callback, thisArg) {
  validateFunction(callback, 'callback');
  const version = state.version(queue);
  for (let index = 0; index < state.size(queue); index++) {
    FunctionPrototypeCall(callback, thisArg, state.value(queue, index),
                          state.key(queue, index), queue);
    if (state.version(queue) !== version) {
      throw new ERR_INVALID_STATE(
        `The ${state.name} was modified during iteration`);
    }
  }
}

// The loops of the static from() methods are kept in functions of their own.
// When V8 optimizes the first long call of from() on stack replacement, the
// optimized code would otherwise include the code after the loop, which has
// no type feedback yet, and deoptimize there on every later call.
function validateNaturalValues(values) {
  for (let i = 0; i < values.length; i++) validateNaturalValue(values[i]);
}

function heapify(heap, size, compare) {
  for (let index = (size - 2) >> kShift; index >= 0; index--) {
    siftDown(heap, size, index, heap[index], compare);
  }
}

function heapifyFifo(heap, sequence, size, compare) {
  for (let index = (size - 2) >> kShift; index >= 0; index--) {
    siftDownFifo(heap, sequence, size, index, compare);
  }
}

function ascendingIntegers(size) {
  const array = [];
  for (let i = 0; i < size; i++) array[i] = i;
  return array;
}

function heapifyNatural(heap, size) {
  for (let index = (size - 2) >> kShift; index >= 0; index--) {
    siftDownNatural(heap, size, index, heap[index]);
  }
}

function heapifyFloat64(heap, size) {
  for (let index = (size - 2) >> kShift; index >= 0; index--) {
    siftDownFloat64(heap, size, index, heap[index]);
  }
}

// Copying first and then changing the copy in place is faster than building
// the array by appending, which grows it several times.
function signedPriorities(values, size, sign) {
  const heap = ArrayPrototypeSlice(values, 0, size);
  if (sign === 1) {
    // Multiplying by 1 would leave every item unchanged.
    for (let i = 0; i < size; i++) validatePriority(heap[i], 'value');
  } else {
    for (let i = 0; i < size; i++) {
      const value = heap[i];
      validatePriority(value, 'value');
      heap[i] = -value;
    }
  }
  return heap;
}

// How many times a queue is put in order again because its comparator modified
// it, before giving up.
const kMaxReorders = 3;

/**
 * A priority queue of any values, ordered by a comparator. pop() removes the
 * item that comes first in the order. push() and pop() take O(log n) time.
 */
class PriorityQueue {
  #heap = [];
  #size = 0;
  #compare;
  // Whether there is no comparator, so that values have to be validated.
  #validate;
  // Whether the functions for the natural order are used. They don't keep equal
  // items in order.
  #natural;
  // With ties: 'fifo', the sequence number of each item in #heap, which
  // increases with each item that is added. Otherwise undefined: keeping
  // equal items in order makes most operations 1.2 to 2 times as slow.
  #sequence;
  #nextSequence = 0;
  #version = 0;

  /**
   * @param {{
   *   compare?: (a: any, b: any) => number,
   *   ties?: 'unspecified' | 'fifo',
   * }} [options]
   */
  constructor(options = kEmptyObject) {
    validateObject(options, 'options');
    const { compare, ties = 'unspecified' } = options;
    if (compare === undefined) {
      this.#compare = defaultCompare;
      this.#validate = true;
    } else {
      validateFunction(compare, 'options.compare');
      this.#compare = compare;
      this.#validate = false;
    }
    validateOneOf(ties, 'options.ties', ['unspecified', 'fifo']);
    if (ties === 'fifo') this.#sequence = [];
    this.#natural = this.#validate && ties !== 'fifo';
  }

  /**
   * Creates a PriorityQueue that holds the items of an iterable. This takes
   * O(n) time, which is faster than pushing the items one at a time.
   * @param {Iterable<any>} iterable
   * @param {{
   *   compare?: (a: any, b: any) => number,
   *   ties?: 'unspecified' | 'fifo',
   * }} [options]
   * @returns {PriorityQueue}
   */
  static from(iterable, options) {
    const queue = new PriorityQueue(options);
    const validate = queue.#validate;
    let heap;
    if (ArrayIsArray(iterable)) {
      heap = ArrayPrototypeSlice(iterable);
      if (validate) validateNaturalValues(heap);
    } else {
      heap = [];
      for (const value of iterable) {
        if (validate) validateNaturalValue(value);
        heap[heap.length] = value;
      }
    }
    const size = heap.length;
    queue.#heap = heap;
    queue.#size = size;
    if (queue.#natural) {
      heapifyNatural(heap, size);
    } else if (queue.#sequence !== undefined) {
      const sequence = ascendingIntegers(size);
      queue.#sequence = sequence;
      queue.#nextSequence = size;
      heapifyFifo(heap, sequence, size, queue.#compare);
    } else {
      heapify(heap, size, queue.#compare);
    }
    return queue;
  }

  /** @type {number} */
  get size() {
    return this.#size;
  }

  // The comparator can throw, or modify the queue. So that no item is lost or
  // duplicated, the queue holds the right items whenever the comparator is
  // called: each step of sifting swaps two items instead of moving a hole. If
  // the comparator modified the queue, the queue is put in order again.

  // Sifts up the item at the index, which is value.
  #siftUp(index, value) {
    if (this.#sequence !== undefined) return this.#siftUpFifo(index, value);
    const heap = this.#heap;
    const compare = this.#compare;
    const version = this.#version;
    while (index > 0) {
      const parent = (index - 1) >> kShift;
      const parentValue = heap[parent];
      const order = compare(value, parentValue);
      if (this.#version !== version) return this.#reorder();
      if (order >= 0) break;
      heap[index] = parentValue;
      heap[parent] = value;
      index = parent;
    }
  }

  // #siftUp() for a queue that keeps equal items in order. The value was added
  // last, so it stays behind the items that it is equal to.
  #siftUpFifo(index, value) {
    const heap = this.#heap;
    const sequence = this.#sequence;
    const compare = this.#compare;
    const version = this.#version;
    const number = this.#nextSequence++;
    sequence[index] = number;
    while (index > 0) {
      const parent = (index - 1) >> kShift;
      const parentValue = heap[parent];
      const order = compare(value, parentValue);
      if (this.#version !== version) return this.#reorder();
      if (!(order < 0)) break;
      heap[index] = parentValue;
      heap[parent] = value;
      sequence[index] = sequence[parent];
      sequence[parent] = number;
      index = parent;
    }
  }

  // Sifts down the first item, which is value.
  #siftDown(value) {
    if (this.#sequence !== undefined) return this.#siftDownFifo(value);
    const heap = this.#heap;
    const size = this.#size;
    const compare = this.#compare;
    const version = this.#version;
    let index = 0;
    for (;;) {
      const first = (index << kShift) + 1;
      if (first >= size) break;
      let best;
      if (first + 3 < size) {
        // The children are read before the comparator can remove them.
        const third = first + 2;
        const v2 = heap[third];
        const v3 = heap[first + 3];
        const a = first + (compare(heap[first + 1], heap[first]) < 0);
        const b = third + (compare(v3, v2) < 0);
        if (this.#version !== version) break;
        best = a + ((b - a) & -(compare(heap[b], heap[a]) < 0));
      } else {
        best = lastChildren(heap, first, size, compare);
      }
      if (this.#version !== version) break;
      const bestValue = heap[best];
      if (compare(bestValue, value) >= 0 || this.#version !== version) break;
      heap[index] = bestValue;
      heap[best] = value;
      index = best;
    }
    if (this.#version !== version) this.#reorder();
  }

  // #siftDown() for a queue that keeps equal items in order. The sequence number
  // of value is the one after those of the items: pop() moves the last item to
  // the front, and pushPop() and replace() put the number of a new item there.
  #siftDownFifo(value) {
    const heap = this.#heap;
    const sequence = this.#sequence;
    const size = this.#size;
    const compare = this.#compare;
    const version = this.#version;
    const number = sequence[size];
    sequence[0] = number;
    let index = 0;
    for (;;) {
      const first = (index << kShift) + 1;
      if (first >= size) break;
      let best;
      if (first + 3 < size) {
        // The children are read before the comparator can remove them.
        const v2 = heap[first + 2];
        const v3 = heap[first + 3];
        const a = first + comesBefore(compare(heap[first + 1], heap[first]),
                                      sequence, first + 1, first);
        const b = first + 2 + comesBefore(compare(v3, v2),
                                          sequence, first + 3, first + 2);
        if (this.#version !== version) break;
        best = a + ((b - a) & -comesBefore(compare(heap[b], heap[a]),
                                           sequence, b, a));
      } else {
        best = lastChildrenFifo(heap, sequence, first, size, compare);
      }
      if (this.#version !== version) break;
      const bestValue = heap[best];
      const order = compare(bestValue, value);
      if (this.#version !== version) break;
      const bestNumber = sequence[best];
      if (order > 0 || (!(order < 0) && bestNumber > number)) break;
      heap[index] = bestValue;
      heap[best] = value;
      sequence[index] = bestNumber;
      sequence[best] = number;
      index = best;
    }
    if (this.#version !== version) this.#reorder();
  }

  #reorder() {
    for (let i = 0; i < kMaxReorders; i++) {
      const version = this.#version;
      const heap = ArrayPrototypeSlice(this.#heap, 0, this.#size);
      let sequence = this.#sequence;
      if (sequence !== undefined) {
        sequence = ArrayPrototypeSlice(sequence, 0, this.#size);
        heapifyFifo(heap, sequence, heap.length, this.#compare);
      } else {
        heapify(heap, heap.length, this.#compare);
      }
      if (this.#version === version) {
        this.#heap = heap;
        this.#sequence = sequence;
        return;
      }
    }
    throw new ERR_INVALID_STATE(
      'The comparator of the PriorityQueue keeps modifying it');
  }

  /**
   * Adds an item.
   * @param {any} value
   * @returns {number} The new size.
   */
  push(value) {
    if (this.#validate) validateNaturalValue(value);
    this.#version = (this.#version + 1) & kVersionMask;
    const size = this.#size;
    this.#size = size + 1;
    if (this.#natural) {
      siftUpNatural(this.#heap, size, value);
      return size + 1;
    }
    this.#heap[size] = value;
    this.#siftUp(size, value);
    return this.#size;
  }

  /**
   * Removes the first item and returns it.
   * @returns {any} The item, or undefined when the queue is empty.
   */
  pop() {
    if (this.#size === 0) return undefined;
    this.#version = (this.#version + 1) & kVersionMask;
    const heap = this.#heap;
    const size = --this.#size;
    const first = heap[0];
    const last = heap[size];
    // The slot is cleared so that the queue does not keep the value alive.
    // Numbers hold no references, and skipping the store for them keeps an
    // array of numbers packed: storing undefined would make it holey, and
    // the sift functions slow down when they see both kinds.
    if (typeof last !== 'number') heap[size] = undefined;
    if (size > 0) {
      if (this.#natural) {
        siftDownNatural(heap, size, 0, last);
      } else {
        heap[0] = last;
        this.#siftDown(last);
      }
    }
    return first;
  }

  /**
   * @returns {any} The first item, or undefined when the queue is empty.
   */
  peek() {
    return this.#size === 0 ? undefined : this.#heap[0];
  }

  /**
   * Adds an item and then removes the first item, in one step. This is
   * faster than push() followed by pop().
   * @param {any} value
   * @returns {any} The item that was removed, which can be value.
   */
  pushPop(value) {
    if (this.#validate) validateNaturalValue(value);
    if (this.#size === 0) return value;
    const heap = this.#heap;
    const first = heap[0];
    const compare = this.#compare;
    const version = this.#version;
    const order = compare(value, first);
    if (this.#version !== version) {
      // The comparator modified the queue.
      priorityQueueState.push(this, value);
      return priorityQueueState.drain(this);
    }
    const sequence = this.#sequence;
    // Of equal items, value was added last.
    if (sequence === undefined ? order <= 0 : order < 0) return value;
    if (sequence !== undefined) sequence[this.#size] = this.#nextSequence++;
    this.#version = (version + 1) & kVersionMask;
    if (this.#natural) {
      siftDownNatural(heap, this.#size, 0, value);
    } else {
      heap[0] = value;
      this.#siftDown(value);
    }
    return first;
  }

  /**
   * Removes the first item and then adds an item, in one step. This is
   * faster than pop() followed by push().
   * @param {any} value
   * @returns {any} The item that was removed, or undefined when the queue
   *   was empty.
   */
  replace(value) {
    if (this.#validate) validateNaturalValue(value);
    this.#version = (this.#version + 1) & kVersionMask;
    const heap = this.#heap;
    if (this.#sequence !== undefined) {
      this.#sequence[this.#size] = this.#nextSequence++;
    }
    if (this.#size === 0) {
      heap[0] = value;
      this.#size = 1;
      return undefined;
    }
    const first = heap[0];
    if (this.#natural) {
      siftDownNatural(heap, this.#size, 0, value);
    } else {
      heap[0] = value;
      this.#siftDown(value);
    }
    return first;
  }

  /** Removes all items. */
  clear() {
    this.#version = (this.#version + 1) & kVersionMask;
    this.#heap = [];
    this.#size = 0;
    if (this.#sequence !== undefined) {
      this.#sequence = [];
      this.#nextSequence = 0;
    }
  }

  /**
   * @returns {any[]} The items, in an unspecified order.
   */
  toArray() {
    return ArrayPrototypeSlice(this.#heap, 0, this.#size);
  }

  /**
   * Calls callback(value, value, queue) for each item, in an unspecified
   * order. Throws if the queue is modified before it is done.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    forEachItem(this, priorityQueueState, callback, thisArg);
  }

  /** @returns {Iterator<any>} The items, in an unspecified order. */
  values() {
    return new HeapIterator(this, priorityQueueState, kValues);
  }

  /**
   * @returns {Iterator<any>} An iterator that removes the items in priority
   *   order.
   */
  drain() {
    return new HeapDrainIterator(this, priorityQueueState);
  }

  [customInspectSymbol](depth, options, inspect) {
    let sorted = this.toArray();
    try {
      const compare = this.#compare;
      if (this.#sequence === undefined) {
        ArrayPrototypeSort(sorted, compare);
      } else {
        const heap = this.toArray();
        const sequence = ArrayPrototypeSlice(this.#sequence, 0, heap.length);
        const indices = ascendingIntegers(heap.length);
        ArrayPrototypeSort(indices, (a, b) =>
          compare(heap[a], heap[b]) || sequence[a] - sequence[b]);
        sorted = ArrayPrototypeMap(indices, (index) => heap[index]);
      }
    } catch {
      // Show the internal order when the comparator throws.
    }
    return inspectStructure('PriorityQueue', this.#size, sorted,
                            depth, options, inspect);
  }

  static {
    const { pop, push } = PriorityQueue.prototype;
    // Not __proto__: null, which would put the object in dictionary mode,
    // where V8 cannot inline the accessors.
    priorityQueueState = {
      name: 'PriorityQueue',
      push: (queue, value) => FunctionPrototypeCall(push, queue, value),
      version: (queue) => queue.#version,
      size: (queue) => queue.#size,
      key: (queue, index) => queue.#heap[index],
      value: (queue, index) => queue.#heap[index],
      drain: (queue) => FunctionPrototypeCall(pop, queue),
    };
  }
}

defineMethodAlias(PriorityQueue, SymbolIterator, 'values');
setToStringTag(PriorityQueue, 'PriorityQueue');

/**
 * A priority queue of numbers. Numbers are compared directly, without calling
 * a comparator.
 */
class Float64PriorityQueue {
  // An array that only ever holds numbers, so V8 stores them unboxed (as
  // doubles or small integers) and the garbage collector does not visit them,
  // as with a Float64Array. Unlike a Float64Array, it is allocated on the
  // JavaScript heap and grows in place. Writes are never past #size, so it
  // has no holes.
  #heap = [];
  #size = 0;
  // The items are stored multiplied by #sign, so that the heap is always a
  // min-heap. Negation is exact, so the items come back unchanged.
  #sign = 0;
  #version = 0;

  /**
   * @param {{ order?: 'ascending' | 'descending' }} [options]
   */
  constructor(options = kEmptyObject) {
    this.#sign = validateOrder(options);
  }

  /**
   * Creates a Float64PriorityQueue that holds the items of an iterable, in
   * O(n) time.
   * @param {Iterable<number>} iterable
   * @param {{ order?: 'ascending' | 'descending' }} [options]
   * @returns {Float64PriorityQueue}
   */
  static from(iterable, options) {
    const queue = new Float64PriorityQueue(options);
    let values = iterable;
    if (!ArrayIsArray(values)) {
      // Index stores are faster than ArrayPrototypePush(), and keep the array
      // free of holes because each one appends.
      values = [];
      for (const value of iterable) values[values.length] = value;
    }
    const size = values.length;
    const heap = signedPriorities(values, size, queue.#sign);
    heapifyFloat64(heap, size);
    queue.#heap = heap;
    queue.#size = size;
    return queue;
  }

  /** @type {number} */
  get size() {
    return this.#size;
  }

  /**
   * @param {number} value
   * @returns {number} The new size.
   */
  push(value) {
    validatePriority(value, 'value');
    this.#version = (this.#version + 1) & kVersionMask;
    const size = this.#size;
    if (size === kMaxArrayLength) {
      throw new ERR_INVALID_STATE('The Float64PriorityQueue is full');
    }
    siftUpFloat64(this.#heap, size, this.#sign * value);
    return this.#size = size + 1;
  }

  /** @returns {number|undefined} */
  pop() {
    if (this.#size === 0) return undefined;
    this.#version = (this.#version + 1) & kVersionMask;
    const heap = this.#heap;
    const size = --this.#size;
    const first = heap[0];
    if (size > 0) siftDownFloat64(heap, size, 0, heap[size]);
    return this.#sign * first;
  }

  /** @returns {number|undefined} */
  peek() {
    return this.#size === 0 ? undefined : this.#sign * this.#heap[0];
  }

  /**
   * @param {number} value
   * @returns {number}
   */
  pushPop(value) {
    validatePriority(value, 'value');
    const heap = this.#heap;
    const signed = this.#sign * value;
    if (this.#size === 0 || signed <= heap[0]) return value;
    this.#version = (this.#version + 1) & kVersionMask;
    const first = heap[0];
    siftDownFloat64(heap, this.#size, 0, signed);
    return this.#sign * first;
  }

  /**
   * @param {number} value
   * @returns {number|undefined}
   */
  replace(value) {
    validatePriority(value, 'value');
    this.#version = (this.#version + 1) & kVersionMask;
    const heap = this.#heap;
    if (this.#size === 0) {
      heap[0] = this.#sign * value;
      this.#size = 1;
      return undefined;
    }
    const first = heap[0];
    siftDownFloat64(heap, this.#size, 0, this.#sign * value);
    return this.#sign * first;
  }

  clear() {
    this.#version = (this.#version + 1) & kVersionMask;
    this.#size = 0;
  }

  /** @returns {number[]} The items, in an unspecified order. */
  toArray() {
    const heap = this.#heap;
    const size = this.#size;
    const sign = this.#sign;
    const array = [];
    for (let i = 0; i < size; i++) ArrayPrototypePush(array, sign * heap[i]);
    return array;
  }

  /** @returns {Float64Array} A copy of the items, in an unspecified order. */
  toFloat64Array() {
    const heap = this.#heap;
    const size = this.#size;
    const sign = this.#sign;
    const array = new Float64Array(size);
    for (let i = 0; i < size; i++) array[i] = sign * heap[i];
    return array;
  }

  /**
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    forEachItem(this, float64PriorityQueueState, callback, thisArg);
  }

  /** @returns {Iterator<number>} */
  values() {
    return new HeapIterator(this, float64PriorityQueueState, kValues);
  }

  /** @returns {Iterator<number>} */
  drain() {
    return new HeapDrainIterator(this, float64PriorityQueueState);
  }

  [customInspectSymbol](depth, options, inspect) {
    // Float64Array sorts numerically, and the items are stored ascending.
    const heap = this.#heap;
    const ordered = new Float64Array(this.#size);
    for (let i = 0; i < ordered.length; i++) ordered[i] = heap[i];
    TypedArrayPrototypeSort(ordered);
    const array = [];
    const sign = this.#sign;
    for (let i = 0; i < ordered.length; i++) {
      ArrayPrototypePush(array, sign * ordered[i]);
    }
    return inspectStructure('Float64PriorityQueue', this.#size, array,
                            depth, options, inspect);
  }

  static {
    const { pop } = Float64PriorityQueue.prototype;
    // Not __proto__: null, which would put the object in dictionary mode,
    // where V8 cannot inline the accessors.
    float64PriorityQueueState = {
      name: 'Float64PriorityQueue',
      version: (queue) => queue.#version,
      size: (queue) => queue.#size,
      key: (queue, index) => queue.#sign * queue.#heap[index],
      value: (queue, index) => queue.#sign * queue.#heap[index],
      drain: (queue) => FunctionPrototypeCall(pop, queue),
    };
  }
}

defineMethodAlias(Float64PriorityQueue, SymbolIterator, 'values');
setToStringTag(Float64PriorityQueue, 'Float64PriorityQueue');

/**
 * A priority queue of unique keys, each with a numeric priority that can be
 * changed while the key is in the queue (decrease-key and increase-key).
 * Keys are compared with SameValueZero, as Map keys are.
 */
class IndexedPriorityQueue {
  // Each key has a slot, an integer handle that does not change while the
  // key is in the queue, so the Map only changes when a key is added or
  // removed. Sifting only moves numbers between typed arrays.
  #slots = new SafeMap(); // key -> slot
  #keys = allocateArray(kInitialCapacity); // slot -> key
  // slot -> heap index, or for a free slot, the next free slot.
  #position = new Int32Array(kInitialCapacity);
  #heap = new Int32Array(kInitialCapacity); // heap index -> slot
  // heap index -> priority multiplied by #sign.
  #priority = new Float64Array(kInitialCapacity);
  #size = 0;
  #used = 0; // The number of slots that have been used.
  #free = -1; // The first free slot.
  #sign = 0;
  #version = 0;

  /**
   * @param {{ order?: 'ascending' | 'descending' }} [options]
   */
  constructor(options = kEmptyObject) {
    this.#sign = validateOrder(options);
  }

  /**
   * Creates an IndexedPriorityQueue from [key, priority] entries, in O(n)
   * time. When a key appears more than once, the last priority is used.
   * @param {Iterable<[any, number]>} entries
   * @param {{ order?: 'ascending' | 'descending' }} [options]
   * @returns {IndexedPriorityQueue}
   */
  static from(entries, options) {
    const queue = new IndexedPriorityQueue(options);
    const slots = queue.#slots;
    const sign = queue.#sign;
    for (const entry of entries) {
      if (entry === null || typeof entry !== 'object') {
        throw new ERR_INVALID_ARG_TYPE('entry', 'Array', entry);
      }
      const { 0: rawKey, 1: priority } = entry;
      validatePriority(priority, 'priority');
      const key = rawKey === 0 ? 0 : rawKey;
      const slot = slots.get(key);
      if (slot !== undefined) {
        queue.#priority[slot] = sign * priority;
        continue;
      }
      const size = queue.#size;
      if (size === queue.#heap.length) queue.#grow();
      slots.set(key, size);
      queue.#keys[size] = key;
      queue.#position[size] = size;
      queue.#heap[size] = size;
      queue.#priority[size] = sign * priority;
      queue.#size = queue.#used = size + 1;
    }
    for (let index = (queue.#size - 2) >> kShift; index >= 0; index--) {
      queue.#siftDown(index, queue.#heap[index], queue.#priority[index]);
    }
    return queue;
  }

  /** @type {number} */
  get size() {
    return this.#size;
  }

  #grow() {
    const capacity = grownCapacity(this.#heap.length, 'IndexedPriorityQueue');
    const keys = this.#keys;
    for (let i = keys.length; i < capacity; i++) {
      ArrayPrototypePush(keys, undefined);
    }
    const position = new Int32Array(capacity);
    TypedArrayPrototypeSet(position, this.#position);
    this.#position = position;
    const heap = new Int32Array(capacity);
    TypedArrayPrototypeSet(heap, this.#heap);
    this.#heap = heap;
    const priority = new Float64Array(capacity);
    TypedArrayPrototypeSet(priority, this.#priority);
    this.#priority = priority;
  }

  #siftUp(index, slot, priority) {
    const heap = this.#heap;
    const priorities = this.#priority;
    const position = this.#position;
    while (index > 0) {
      const parent = (index - 1) >> kShift;
      const parentPriority = priorities[parent];
      if (priority >= parentPriority) break;
      const parentSlot = heap[parent];
      priorities[index] = parentPriority;
      heap[index] = parentSlot;
      position[parentSlot] = index;
      index = parent;
    }
    priorities[index] = priority;
    heap[index] = slot;
    position[slot] = index;
  }

  #siftDown(index, slot, priority) {
    const heap = this.#heap;
    const priorities = this.#priority;
    const position = this.#position;
    const size = this.#size;
    for (;;) {
      const first = (index << kShift) + 1;
      if (first >= size) break;
      const best = first + 3 < size ?
        smallestOfFour(priorities, first) :
        smallestChild(priorities, first, size);
      const bestPriority = priorities[best];
      if (bestPriority >= priority) break;
      const bestSlot = heap[best];
      priorities[index] = bestPriority;
      heap[index] = bestSlot;
      position[bestSlot] = index;
      index = best;
    }
    priorities[index] = priority;
    heap[index] = slot;
    position[slot] = index;
  }

  // Removes the item at a heap index, which must be < #size.
  #removeAt(index) {
    const slot = this.#heap[index];
    this.#keys[slot] = undefined;
    this.#position[slot] = this.#free;
    this.#free = slot;
    const size = --this.#size;
    if (index === size) return;
    const lastSlot = this.#heap[size];
    const lastPriority = this.#priority[size];
    if (index > 0 &&
        lastPriority < this.#priority[(index - 1) >> kShift]) {
      this.#siftUp(index, lastSlot, lastPriority);
    } else {
      this.#siftDown(index, lastSlot, lastPriority);
    }
  }

  /**
   * Adds a key with a priority, or changes the priority of a key that is
   * already in the queue.
   * @param {any} key
   * @param {number} priority
   * @returns {IndexedPriorityQueue} The queue.
   */
  set(key, priority) {
    validatePriority(priority, 'priority');
    // As in a Map, a key of -0 is stored as +0.
    if (key === 0) key = 0;
    this.#version = (this.#version + 1) & kVersionMask;
    const signed = this.#sign * priority;
    let slot = this.#slots.get(key);
    if (slot !== undefined) {
      const index = this.#position[slot];
      const old = this.#priority[index];
      if (signed < old) {
        this.#siftUp(index, slot, signed);
      } else if (signed > old) {
        this.#siftDown(index, slot, signed);
      } else {
        this.#priority[index] = signed;
      }
      return this;
    }
    const size = this.#size;
    if (this.#free !== -1) {
      slot = this.#free;
      this.#free = this.#position[slot];
    } else {
      if (this.#used === this.#heap.length) this.#grow();
      slot = this.#used++;
    }
    this.#slots.set(key, slot);
    this.#keys[slot] = key;
    this.#size = size + 1;
    this.#siftUp(size, slot, signed);
    return this;
  }

  /**
   * @param {any} key
   * @returns {number|undefined} The priority of key, or undefined when key
   *   is not in the queue.
   */
  get(key) {
    const slot = this.#slots.get(key);
    if (slot === undefined) return undefined;
    return this.#sign * this.#priority[this.#position[slot]];
  }

  /**
   * @param {any} key
   * @returns {boolean}
   */
  has(key) {
    return this.#slots.has(key);
  }

  /**
   * @param {any} key
   * @returns {boolean} Whether key was in the queue.
   */
  delete(key) {
    const slot = this.#slots.get(key);
    if (slot === undefined) return false;
    this.#version = (this.#version + 1) & kVersionMask;
    this.#slots.delete(key);
    this.#removeAt(this.#position[slot]);
    return true;
  }

  /**
   * @returns {any} The key with the first priority, or undefined when the
   *   queue is empty.
   */
  peek() {
    return this.#size === 0 ? undefined : this.#keys[this.#heap[0]];
  }

  /**
   * @returns {number|undefined} The first priority, or undefined when the
   *   queue is empty.
   */
  peekPriority() {
    return this.#size === 0 ? undefined : this.#sign * this.#priority[0];
  }

  /**
   * Removes the key with the first priority and returns it.
   * @returns {any} The key, or undefined when the queue is empty.
   */
  pop() {
    if (this.#size === 0) return undefined;
    this.#version = (this.#version + 1) & kVersionMask;
    const key = this.#keys[this.#heap[0]];
    this.#slots.delete(key);
    this.#removeAt(0);
    return key;
  }

  /** Removes all keys. */
  clear() {
    this.#version = (this.#version + 1) & kVersionMask;
    this.#slots.clear();
    this.#keys = allocateArray(kInitialCapacity);
    this.#position = new Int32Array(kInitialCapacity);
    this.#heap = new Int32Array(kInitialCapacity);
    this.#priority = new Float64Array(kInitialCapacity);
    this.#size = 0;
    this.#used = 0;
    this.#free = -1;
  }

  /**
   * Calls callback(priority, key, queue) for each key, in an unspecified
   * order. Throws if the queue is modified before it is done.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    forEachItem(this, indexedPriorityQueueState, callback, thisArg);
  }

  /** @returns {Iterator<any>} The keys, in an unspecified order. */
  keys() {
    return new HeapIterator(this, indexedPriorityQueueState, kKeys);
  }

  /** @returns {Iterator<number>} The priorities, in an unspecified order. */
  values() {
    return new HeapIterator(this, indexedPriorityQueueState, kValues);
  }

  /** @returns {Iterator<[any, number]>} [key, priority] pairs. */
  entries() {
    return new HeapIterator(this, indexedPriorityQueueState, kEntries);
  }

  /**
   * @returns {Iterator<[any, number]>} An iterator that removes the keys in
   *   priority order, and returns [key, priority] pairs.
   */
  drain() {
    return new HeapDrainIterator(this, indexedPriorityQueueState);
  }

  [customInspectSymbol](depth, options, inspect) {
    const size = this.#size;
    const heap = this.#heap;
    const priorities = this.#priority;
    const indices = [];
    for (let i = 0; i < size; i++) ArrayPrototypePush(indices, i);
    ArrayPrototypeSort(indices, (a, b) => {
      const difference = priorities[a] - priorities[b];
      return difference < 0 ? -1 : (difference > 0 ? 1 : 0);
    });
    const entries = [];
    for (let i = 0; i < size; i++) {
      const index = indices[i];
      ArrayPrototypePush(entries, [this.#keys[heap[index]],
                                   this.#sign * priorities[index]]);
    }
    return inspectStructure('IndexedPriorityQueue', size, entries,
                            depth, options, inspect);
  }

  static {
    const { pop } = IndexedPriorityQueue.prototype;
    // Not __proto__: null, which would put the object in dictionary mode,
    // where V8 cannot inline the accessors.
    indexedPriorityQueueState = {
      name: 'IndexedPriorityQueue',
      version: (queue) => queue.#version,
      size: (queue) => queue.#size,
      key: (queue, index) => queue.#keys[queue.#heap[index]],
      value: (queue, index) => queue.#sign * queue.#priority[index],
      drain: (queue) => {
        const priority = queue.#sign * queue.#priority[0];
        return [FunctionPrototypeCall(pop, queue), priority];
      },
    };
  }
}

defineMethodAlias(IndexedPriorityQueue, SymbolIterator, 'entries');
setToStringTag(IndexedPriorityQueue, 'IndexedPriorityQueue');

module.exports = {
  Float64PriorityQueue,
  IndexedPriorityQueue,
  PriorityQueue,
};
