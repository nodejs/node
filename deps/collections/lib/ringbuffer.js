'use strict';

const {
  ArrayPrototypePush,
  ArrayPrototypeSlice,
  Float64Array,
  FunctionPrototypeCall,
  MathMin,
  MathTrunc,
  NumberIsNaN,
  SymbolIterator,
  TypedArrayPrototypeSet,
  TypedArrayPrototypeSubarray,
} = require('./internal/primordials');

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_STATE,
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
  allocateArray,
  defineMethodAlias,
  kEntries,
  kKeys,
  kMaxPowerOfTwo,
  kValues,
  nextPowerOfTwo,
  sameValueZero,
  setToStringTag,
  setupIteratorClass,
} = require('./internal/collections');

// Typed arrays of up to 64 bytes are allocated on the JavaScript heap; larger
// ones need a separate backing store, which takes about 50 times as long to
// allocate. So the buffers start with 8 slots.
const kInitialCapacity = 8;

// What push() and unshift() do when the size reaches the limit (see #limit).
// One field holds it, so that the overwrite path tests a single value.
const kGrow = 0;
const kOverwrite = 1;
const kThrow = 2;

// Converts an index the way Array.prototype.at() does, with a fast path for
// the common case of an integer.
function toIndex(index) {
  if (typeof index === 'number' && MathTrunc(index) === index) return index;
  index = +index;
  return NumberIsNaN(index) ? 0 : MathTrunc(index);
}

function validateCapacity(options) {
  validateObject(options, 'options');
  const { capacity = Infinity, overflow = 'overwrite' } = options;
  if (capacity !== Infinity) {
    validateInteger(capacity, 'options.capacity', 1, kMaxPowerOfTwo);
  }
  validateOneOf(overflow, 'options.overflow', ['overwrite', 'throw']);
  return { capacity, overflow: overflow === 'overwrite' ? kOverwrite : kThrow };
}

function whenFull(limit, capacity, overflow) {
  return limit === capacity ? overflow : kGrow;
}

// The smaller of the capacity and the storage length. Math.min() would
// return a heap number when the capacity is Infinity, which changes the field
// representation and makes every instance's map polymorphic.
function limitFor(capacity, length) {
  return capacity < length ? capacity : length;
}

function validateCount(count) {
  validateInteger(count, 'count', 0);
}

function inspectStructure(name, size, array, depth, options, inspect) {
  if (depth < 0) return options.stylize(`[${name}]`, 'special');
  const opts = {
    ...options,
    depth: options.depth == null ? null : options.depth - 1,
  };
  return `${name}(${size}) ${inspect(array, opts)}`;
}

// Iteration follows the rules for Map iterators: an iterator is live, so
// items that are pushed before it reaches the end are visited, and items that
// are removed before it reaches them are not. It tracks its position as an
// absolute index (the number of the item since the buffer was created, minus
// the number of unshifts), so removing items from the front does not make it
// skip any. Once an iterator has returned done, it stays done.
//
// The absolute index of the front item is #offset + #head. #offset changes
// only when the head wraps around the end of the storage, when the storage
// grows, and on bulk removals, so the common operations don't pay for a
// separate counter.
// Accessors for the private state of each class, set in their static blocks.
let ringBufferState;
let float64RingBufferState;

class RingBufferIterator {
  #ring;
  #state;
  #kind = 0;
  #next = 0;

  constructor(ring, state, kind) {
    this.#ring = ring;
    this.#state = state;
    this.#kind = kind;
    this.#next = state.base(ring);
  }

  next() {
    const ring = this.#ring;
    if (ring === undefined) {
      return { value: undefined, done: true };
    }
    const state = this.#state;
    const base = state.base(ring);
    let index = this.#next - base;
    // The item was removed from the front, so continue with the front item.
    if (index < 0) index = 0;
    if (index >= state.size(ring)) {
      this.#ring = undefined;
      return { value: undefined, done: true };
    }
    this.#next = base + index + 1;
    let value;
    if (this.#kind === kValues) {
      value = state.value(ring, index);
    } else if (this.#kind === kKeys) {
      value = index;
    } else {
      value = [index, state.value(ring, index)];
    }
    return { value, done: false };
  }
}

setupIteratorClass(RingBufferIterator, 'RingBuffer Iterator');

/**
 * A double-ended queue in a circular buffer. Adding and removing items at
 * either end and reading by index are all O(1).
 */
class RingBuffer {
  #buffer;
  #mask = 0;
  #head = 0;
  #size = 0;
  // #offset + #head is the absolute index of the front item. See
  // RingBufferIterator.
  #offset = 0;
  #capacity = 0;
  // The size at which push() and unshift() leave the fast path: the smaller
  // of the capacity and the length of the storage. It is always a small
  // integer, unlike #capacity, which can be Infinity.
  #limit = 0;
  // kGrow, or the overflow mode once #limit is the capacity.
  #whenFull = kGrow;
  // kOverwrite or kThrow.
  #overflow = kOverwrite;

  /**
   * @param {{
   *   capacity?: number,
   *   overflow?: 'overwrite' | 'throw',
   * }} [options]
   */
  constructor(options = kEmptyObject) {
    const { capacity, overflow } = validateCapacity(options);
    this.#capacity = capacity;
    this.#overflow = overflow;
    const initial = nextPowerOfTwo(MathMin(capacity, kInitialCapacity));
    this.#buffer = allocateArray(initial);
    this.#mask = initial - 1;
    this.#limit = limitFor(capacity, initial);
    this.#whenFull = whenFull(this.#limit, capacity, overflow);
  }

  /**
   * Creates a RingBuffer that holds the items of an iterable. With a bounded
   * capacity and overflow 'overwrite', only the last items are kept.
   * @param {Iterable<any>} iterable
   * @param {object} [options]
   * @returns {RingBuffer}
   */
  static from(iterable, options) {
    const ring = new RingBuffer(options);
    for (const value of iterable) ring.push(value);
    return ring;
  }

  /** @type {number} */
  get size() {
    return this.#size;
  }

  /**
   * The maximum number of items, or Infinity when the buffer grows as needed.
   * @type {number}
   */
  get capacity() {
    return this.#capacity;
  }

  #grow() {
    const buffer = this.#buffer;
    const mask = this.#mask;
    const head = this.#head;
    const size = this.#size;
    const grown = allocateArray((mask + 1) * 2);
    for (let i = 0; i < size; i++) grown[i] = buffer[(head + i) & mask];
    this.#offset += head;
    this.#buffer = grown;
    this.#mask = grown.length - 1;
    this.#head = 0;
    this.#limit = limitFor(this.#capacity, grown.length);
    this.#whenFull = whenFull(this.#limit, this.#capacity, this.#overflow);
  }

  #throwFull() {
    throw new ERR_INVALID_STATE('The RingBuffer is full');
  }

  /**
   * Adds an item at the back. When the buffer is full and overflow is
   * 'overwrite', the item at the front is removed to make room.
   * @param {any} value
   * @returns {number} The new size.
   */
  push(value) {
    const size = this.#size;
    if (size >= this.#limit) {
      const whenFull = this.#whenFull;
      if (whenFull === kOverwrite) {
        // The new item takes the place after the back item, and the front
        // item is dropped.
        const buffer = this.#buffer;
        const mask = this.#mask;
        const head = this.#head;
        buffer[head] = undefined;
        buffer[(head + size) & mask] = value;
        this.#advanceHead(head, mask);
        return size;
      }
      if (whenFull === kThrow) this.#throwFull();
      this.#grow();
    }
    this.#buffer[(this.#head + size) & this.#mask] = value;
    return this.#size = size + 1;
  }

  #advanceHead(head, mask) {
    const next = (head + 1) & mask;
    if (next === 0) this.#offset += mask + 1;
    this.#head = next;
  }

  /**
   * Adds an item at the front. When the buffer is full and overflow is
   * 'overwrite', the item at the back is removed to make room.
   * @param {any} value
   * @returns {number} The new size.
   */
  unshift(value) {
    let size = this.#size;
    if (size >= this.#limit) {
      const whenFull = this.#whenFull;
      if (whenFull === kGrow) {
        this.#grow();
      } else {
        if (whenFull === kThrow) this.#throwFull();
        this.pop();
        size--;
      }
    }
    const mask = this.#mask;
    const head = (this.#head - 1) & mask;
    if (head === mask) this.#offset -= mask + 1;
    this.#head = head;
    this.#buffer[head] = value;
    return this.#size = size + 1;
  }

  /**
   * Removes and returns the item at the front.
   * @returns {any} The item, or undefined when the buffer is empty.
   */
  shift() {
    const size = this.#size;
    if (size === 0) return undefined;
    const buffer = this.#buffer;
    const head = this.#head;
    const value = buffer[head];
    buffer[head] = undefined;
    this.#advanceHead(head, this.#mask);
    this.#size = size - 1;
    return value;
  }

  /**
   * Removes and returns the item at the back.
   * @returns {any} The item, or undefined when the buffer is empty.
   */
  pop() {
    const size = this.#size - 1;
    if (size < 0) return undefined;
    const buffer = this.#buffer;
    const index = (this.#head + size) & this.#mask;
    const value = buffer[index];
    buffer[index] = undefined;
    this.#size = size;
    return value;
  }

  /**
   * Returns the item at an index. A negative index counts back from the end.
   * @param {number} index
   * @returns {any} The item, or undefined when the index is out of range.
   */
  at(index) {
    index = toIndex(index);
    const size = this.#size;
    if (index < 0) index += size;
    if (index < 0 || index >= size) return undefined;
    return this.#buffer[(this.#head + index) & this.#mask];
  }

  /**
   * Replaces the item at an index. A negative index counts back from the end.
   * @param {number} index
   * @param {any} value
   */
  set(index, value) {
    index = toIndex(index);
    const size = this.#size;
    if (index < -size || index >= size) {
      throw new ERR_OUT_OF_RANGE('index', `>= ${-size} and < ${size}`, index);
    }
    if (index < 0) index += size;
    this.#buffer[(this.#head + index) & this.#mask] = value;
  }

  /**
   * Returns whether the buffer has an item that is the same as value, as by
   * the SameValueZero algorithm.
   * @param {any} value
   * @returns {boolean}
   */
  includes(value) {
    const buffer = this.#buffer;
    const mask = this.#mask;
    const head = this.#head;
    for (let i = 0; i < this.#size; i++) {
      if (sameValueZero(buffer[(head + i) & mask], value)) return true;
    }
    return false;
  }

  /**
   * Removes up to count items from the front.
   * @param {number} count
   * @returns {number} The number of items removed.
   */
  trimFront(count) {
    validateCount(count);
    count = MathMin(count, this.#size);
    const buffer = this.#buffer;
    const mask = this.#mask;
    const head = this.#head;
    for (let i = 0; i < count; i++) buffer[(head + i) & mask] = undefined;
    this.#offset += (head + count) & ~mask;
    this.#head = (head + count) & mask;
    this.#size -= count;
    return count;
  }

  /**
   * Removes up to count items from the back.
   * @param {number} count
   * @returns {number} The number of items removed.
   */
  trimBack(count) {
    validateCount(count);
    count = MathMin(count, this.#size);
    const buffer = this.#buffer;
    const mask = this.#mask;
    const end = this.#head + this.#size;
    for (let i = 1; i <= count; i++) buffer[(end - i) & mask] = undefined;
    this.#size -= count;
    return count;
  }

  /** Removes all items. */
  clear() {
    this.trimFront(this.#size);
    this.#offset += this.#head;
    this.#head = 0;
  }

  /**
   * @returns {any[]} The items, from front to back.
   */
  toArray() {
    const buffer = this.#buffer;
    const mask = this.#mask;
    const head = this.#head;
    const size = this.#size;
    const end = head + size;
    // The storage has no holes, so neither do its slices.
    if (end <= mask + 1) return ArrayPrototypeSlice(buffer, head, end);
    const array = ArrayPrototypeSlice(buffer, head);
    const wrapped = end & mask;
    for (let i = 0; i < wrapped; i++) array[array.length] = buffer[i];
    return array;
  }

  /**
   * Calls callback(value, index, ring) for each item, from front to back.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    let next = this.#offset + this.#head;
    for (;;) {
      const base = this.#offset + this.#head;
      let index = next - base;
      if (index < 0) index = 0;
      if (index >= this.#size) return;
      next = base + index + 1;
      FunctionPrototypeCall(callback, thisArg,
                            this.#buffer[(this.#head + index) & this.#mask],
                            index, this);
    }
  }

  /** @returns {Iterator<number>} The indices of the items. */
  keys() {
    return new RingBufferIterator(this, ringBufferState, kKeys);
  }

  /** @returns {Iterator<any>} The items, from front to back. */
  values() {
    return new RingBufferIterator(this, ringBufferState, kValues);
  }

  /** @returns {Iterator<[number, any]>} [index, item] pairs. */
  entries() {
    return new RingBufferIterator(this, ringBufferState, kEntries);
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectStructure('RingBuffer', this.#size, this.toArray(),
                            depth, options, inspect);
  }

  static {
    // Not __proto__: null, which would put the object in dictionary mode,
    // where V8 cannot inline the accessors.
    ringBufferState = {
      base: (ring) => ring.#offset + ring.#head,
      size: (ring) => ring.#size,
      value: (ring, index) => ring.#buffer[(ring.#head + index) & ring.#mask],
    };
  }
}

defineMethodAlias(RingBuffer, SymbolIterator, 'values');
setToStringTag(RingBuffer, 'RingBuffer');

function validateNumberValue(value) {
  if (typeof value !== 'number') {
    throw new ERR_INVALID_ARG_TYPE('value', 'number', value);
  }
}

/**
 * A RingBuffer of numbers, stored in a Float64Array. Its items are not
 * objects, so the garbage collector does not need to visit them.
 */
class Float64RingBuffer {
  #buffer;
  #mask = 0;
  #head = 0;
  #size = 0;
  #offset = 0;
  #capacity = 0;
  #limit = 0;
  #whenFull = kGrow;
  #overflow = kOverwrite;

  /**
   * @param {{
   *   capacity?: number,
   *   overflow?: 'overwrite' | 'throw',
   * }} [options]
   */
  constructor(options = kEmptyObject) {
    const { capacity, overflow } = validateCapacity(options);
    this.#capacity = capacity;
    this.#overflow = overflow;
    const initial = nextPowerOfTwo(MathMin(capacity, kInitialCapacity));
    this.#buffer = new Float64Array(initial);
    this.#mask = initial - 1;
    this.#limit = limitFor(capacity, initial);
    this.#whenFull = whenFull(this.#limit, capacity, overflow);
  }

  /**
   * @param {Iterable<number>} iterable
   * @param {object} [options]
   * @returns {Float64RingBuffer}
   */
  static from(iterable, options) {
    const ring = new Float64RingBuffer(options);
    for (const value of iterable) ring.push(value);
    return ring;
  }

  /** @type {number} */
  get size() {
    return this.#size;
  }

  /** @type {number} */
  get capacity() {
    return this.#capacity;
  }

  #grow() {
    const buffer = this.#buffer;
    const head = this.#head;
    const grown = new Float64Array(buffer.length * 2);
    // The items are buffer[head..] followed by buffer[..head].
    TypedArrayPrototypeSet(grown, TypedArrayPrototypeSubarray(buffer, head));
    TypedArrayPrototypeSet(grown, TypedArrayPrototypeSubarray(buffer, 0, head),
                           buffer.length - head);
    this.#offset += head;
    this.#buffer = grown;
    this.#mask = grown.length - 1;
    this.#head = 0;
    this.#limit = limitFor(this.#capacity, grown.length);
    this.#whenFull = whenFull(this.#limit, this.#capacity, this.#overflow);
  }

  #throwFull() {
    throw new ERR_INVALID_STATE('The Float64RingBuffer is full');
  }

  /**
   * @param {number} value
   * @returns {number} The new size.
   */
  push(value) {
    validateNumberValue(value);
    const size = this.#size;
    if (size >= this.#limit) {
      const whenFull = this.#whenFull;
      if (whenFull === kOverwrite) {
        const head = this.#head;
        const mask = this.#mask;
        this.#buffer[(head + size) & mask] = value;
        this.#advanceHead(head, mask);
        return size;
      }
      if (whenFull === kThrow) this.#throwFull();
      this.#grow();
    }
    this.#buffer[(this.#head + size) & this.#mask] = value;
    return this.#size = size + 1;
  }

  #advanceHead(head, mask) {
    const next = (head + 1) & mask;
    if (next === 0) this.#offset += mask + 1;
    this.#head = next;
  }

  /**
   * @param {number} value
   * @returns {number} The new size.
   */
  unshift(value) {
    validateNumberValue(value);
    let size = this.#size;
    if (size >= this.#limit) {
      const whenFull = this.#whenFull;
      if (whenFull === kGrow) {
        this.#grow();
      } else {
        if (whenFull === kThrow) this.#throwFull();
        size--;
      }
    }
    const mask = this.#mask;
    const head = (this.#head - 1) & mask;
    if (head === mask) this.#offset -= mask + 1;
    this.#head = head;
    this.#buffer[head] = value;
    return this.#size = size + 1;
  }

  /** @returns {number|undefined} */
  shift() {
    const size = this.#size;
    if (size === 0) return undefined;
    const head = this.#head;
    const value = this.#buffer[head];
    this.#advanceHead(head, this.#mask);
    this.#size = size - 1;
    return value;
  }

  /** @returns {number|undefined} */
  pop() {
    const size = this.#size - 1;
    if (size < 0) return undefined;
    this.#size = size;
    return this.#buffer[(this.#head + size) & this.#mask];
  }

  /**
   * @param {number} index
   * @returns {number|undefined}
   */
  at(index) {
    index = toIndex(index);
    const size = this.#size;
    if (index < 0) index += size;
    if (index < 0 || index >= size) return undefined;
    return this.#buffer[(this.#head + index) & this.#mask];
  }

  /**
   * @param {number} index
   * @param {number} value
   */
  set(index, value) {
    validateNumberValue(value);
    index = toIndex(index);
    const size = this.#size;
    if (index < -size || index >= size) {
      throw new ERR_OUT_OF_RANGE('index', `>= ${-size} and < ${size}`, index);
    }
    if (index < 0) index += size;
    this.#buffer[(this.#head + index) & this.#mask] = value;
  }

  /**
   * @param {any} value
   * @returns {boolean}
   */
  includes(value) {
    if (typeof value !== 'number') return false;
    const buffer = this.#buffer;
    const mask = this.#mask;
    const head = this.#head;
    for (let i = 0; i < this.#size; i++) {
      if (sameValueZero(buffer[(head + i) & mask], value)) return true;
    }
    return false;
  }

  /**
   * @param {number} count
   * @returns {number} The number of items removed.
   */
  trimFront(count) {
    validateCount(count);
    count = MathMin(count, this.#size);
    const head = this.#head;
    const mask = this.#mask;
    this.#offset += (head + count) & ~mask;
    this.#head = (head + count) & mask;
    this.#size -= count;
    return count;
  }

  /**
   * @param {number} count
   * @returns {number} The number of items removed.
   */
  trimBack(count) {
    validateCount(count);
    count = MathMin(count, this.#size);
    this.#size -= count;
    return count;
  }

  clear() {
    this.#offset += this.#head + this.#size;
    this.#size = 0;
    this.#head = 0;
  }

  /** @returns {number[]} */
  toArray() {
    const buffer = this.#buffer;
    const mask = this.#mask;
    const head = this.#head;
    const size = this.#size;
    const array = [];
    for (let i = 0; i < size; i++) {
      ArrayPrototypePush(array, buffer[(head + i) & mask]);
    }
    return array;
  }

  /** @returns {Float64Array} A copy of the items, from front to back. */
  toFloat64Array() {
    const buffer = this.#buffer;
    const head = this.#head;
    const size = this.#size;
    const array = new Float64Array(size);
    const first = MathMin(size, buffer.length - head);
    TypedArrayPrototypeSet(array,
                           TypedArrayPrototypeSubarray(buffer, head, head + first));
    if (first < size) {
      TypedArrayPrototypeSet(array,
                             TypedArrayPrototypeSubarray(buffer, 0, size - first),
                             first);
    }
    return array;
  }

  /**
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    let next = this.#offset + this.#head;
    for (;;) {
      const base = this.#offset + this.#head;
      let index = next - base;
      if (index < 0) index = 0;
      if (index >= this.#size) return;
      next = base + index + 1;
      FunctionPrototypeCall(callback, thisArg,
                            this.#buffer[(this.#head + index) & this.#mask],
                            index, this);
    }
  }

  /** @returns {Iterator<number>} */
  keys() {
    return new RingBufferIterator(this, float64RingBufferState, kKeys);
  }

  /** @returns {Iterator<number>} */
  values() {
    return new RingBufferIterator(this, float64RingBufferState, kValues);
  }

  /** @returns {Iterator<[number, number]>} */
  entries() {
    return new RingBufferIterator(this, float64RingBufferState, kEntries);
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectStructure('Float64RingBuffer', this.#size, this.toArray(),
                            depth, options, inspect);
  }

  static {
    // Not __proto__: null, which would put the object in dictionary mode,
    // where V8 cannot inline the accessors.
    float64RingBufferState = {
      base: (ring) => ring.#offset + ring.#head,
      size: (ring) => ring.#size,
      value: (ring, index) => ring.#buffer[(ring.#head + index) & ring.#mask],
    };
  }
}

defineMethodAlias(Float64RingBuffer, SymbolIterator, 'values');
setToStringTag(Float64RingBuffer, 'Float64RingBuffer');

let slidingWindowState;

function validateWindowOptions(options) {
  validateObject(options, 'options');
  const { capacity } = options;
  validateInteger(capacity, 'options.capacity', 1, kMaxPowerOfTwo);
  return capacity;
}

/**
 * The most recent items pushed, up to a fixed capacity. Pushing into a full
 * window replaces the oldest item. Items can only be added at the back, so
 * the hot path does less work than a RingBuffer with a capacity.
 */
class SlidingWindow {
  // Until the window is first full, the items are #buffer[0..#size), and it
  // grows by appending. From then on its length is #capacity, and pushing
  // writes over the front item. So the slot to write never needs masking or
  // clearing.
  #buffer;
  #capacity = 0;
  // Always 0 until the window is full.
  #head = 0;
  #size = 0;
  // #offset + #head is the absolute index of the front item. See
  // RingBufferIterator.
  #offset = 0;

  /**
   * @param {{ capacity: number }} options
   */
  constructor(options) {
    const capacity = validateWindowOptions(options);
    this.#capacity = capacity;
    this.#buffer = allocateArray(MathMin(capacity, kInitialCapacity));
  }

  /**
   * Creates a SlidingWindow and pushes each item of an iterable into it, so
   * it keeps the last capacity items.
   * @param {Iterable<any>} iterable
   * @param {{ capacity: number }} options
   * @returns {SlidingWindow}
   */
  static from(iterable, options) {
    const window = new SlidingWindow(options);
    for (const value of iterable) window.push(value);
    return window;
  }

  /** @type {number} */
  get size() {
    return this.#size;
  }

  /** @type {number} */
  get capacity() {
    return this.#capacity;
  }

  /**
   * Adds an item at the back. When the window is full, the front item is
   * removed.
   * @param {any} value
   * @returns {number} The new size.
   */
  push(value) {
    const size = this.#size;
    const capacity = this.#capacity;
    if (size === capacity) {
      const head = this.#head;
      this.#buffer[head] = value;
      let next = head + 1;
      if (next === capacity) {
        next = 0;
        this.#offset += capacity;
      }
      this.#head = next;
      return size;
    }
    // The head is 0, and the store appends or fills a slot from
    // allocateArray(), so the storage stays free of holes.
    this.#buffer[size] = value;
    return this.#size = size + 1;
  }

  /**
   * Returns the item at an index; 0 is the oldest item. A negative index
   * counts back from the newest item.
   * @param {number} index
   * @returns {any}
   */
  at(index) {
    index = toIndex(index);
    const size = this.#size;
    if (index < 0) index += size;
    if (index < 0 || index >= size) return undefined;
    let slot = this.#head + index;
    if (slot >= this.#capacity) slot -= this.#capacity;
    return this.#buffer[slot];
  }

  /**
   * Returns whether the window has an item that is the same as value, as by
   * the SameValueZero algorithm.
   * @param {any} value
   * @returns {boolean}
   */
  includes(value) {
    const buffer = this.#buffer;
    for (let i = 0; i < this.#size; i++) {
      if (sameValueZero(buffer[i], value)) return true;
    }
    return false;
  }

  /** Removes all items. */
  clear() {
    this.#offset += this.#head + this.#size;
    this.#head = 0;
    this.#size = 0;
    // Drops the references to the items.
    this.#buffer = allocateArray(MathMin(this.#capacity, kInitialCapacity));
  }

  /**
   * @returns {any[]} The items, from oldest to newest.
   */
  toArray() {
    const buffer = this.#buffer;
    const head = this.#head;
    const size = this.#size;
    const array = ArrayPrototypeSlice(buffer, head, size);
    for (let i = 0; i < head; i++) array[array.length] = buffer[i];
    return array;
  }

  /**
   * Calls callback(value, index, window) for each item, from oldest to
   * newest.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    let next = this.#offset + this.#head;
    for (;;) {
      const base = this.#offset + this.#head;
      let index = next - base;
      if (index < 0) index = 0;
      if (index >= this.#size) return;
      next = base + index + 1;
      let slot = this.#head + index;
      if (slot >= this.#capacity) slot -= this.#capacity;
      FunctionPrototypeCall(callback, thisArg, this.#buffer[slot], index, this);
    }
  }

  /** @returns {Iterator<number>} The indices of the items. */
  keys() {
    return new RingBufferIterator(this, slidingWindowState, kKeys);
  }

  /** @returns {Iterator<any>} The items, from oldest to newest. */
  values() {
    return new RingBufferIterator(this, slidingWindowState, kValues);
  }

  /** @returns {Iterator<[number, any]>} [index, item] pairs. */
  entries() {
    return new RingBufferIterator(this, slidingWindowState, kEntries);
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectStructure('SlidingWindow', this.#size, this.toArray(),
                            depth, options, inspect);
  }

  static {
    // Not __proto__: null, which would put the object in dictionary mode,
    // where V8 cannot inline the accessors.
    slidingWindowState = {
      base: (window) => window.#offset + window.#head,
      size: (window) => window.#size,
      value: (window, index) => {
        let slot = window.#head + index;
        if (slot >= window.#capacity) slot -= window.#capacity;
        return window.#buffer[slot];
      },
    };
  }
}

defineMethodAlias(SlidingWindow, SymbolIterator, 'values');
setToStringTag(SlidingWindow, 'SlidingWindow');

module.exports = {
  Float64RingBuffer,
  RingBuffer,
  SlidingWindow,
};
