'use strict';

const {
  ArrayPrototypePush,
  FunctionPrototypeCall,
  Int32Array,
  SymbolIterator,
  TypedArrayPrototypeFill,
  TypedArrayPrototypeSet,
} = require('./internal/primordials');

const {
  codes: {
    ERR_INVALID_ARG_VALUE,
    ERR_INVALID_STATE,
  },
} = require('./internal/errors');
const {
  validateFunction,
} = require('./internal/validators');
const {
  customInspectSymbol,
} = require('./internal/util');
const {
  allocateArray,
  defineMethodAlias,
  kEntries,
  kKeys,
  kValues,
  setToStringTag,
  setupIteratorClass,
} = require('./internal/collections');

// The nodes are stored as a structure of arrays: the node in slot s has the
// value values[s], and its neighbours are the slots next[s] and prev[s]. Slot
// 0 is a sentinel that links the back of the list to the front, so the list
// is circular and linking and unlinking a node never needs a branch.
//
// A handle is the number generation * 2 ** 26 + slot. The generation of a slot
// is incremented each time its node is removed, so the handle of a removed
// node does not match the node that later reuses its slot. Generations wrap
// at 2 ** 27, so handles are integers below 2 ** 53. A handle only becomes
// valid again after its slot has been reused 2 ** 27 times. The generation of
// a free slot is stored inverted (as ~generation, which is negative), so a
// number that was never handed out cannot name a free slot.
const kSlotBits = 26;
const kStride = 2 ** kSlotBits;
const kSlotMask = kStride - 1;
const kGenerationMask = 2 ** 27 - 1;
const kMaxCapacity = kStride;
const kInitialCapacity = 16;

const kNotAHandle = 'is not the handle of a node in this list';

// Iteration follows the rules for Map iterators. An iterator (or a forEach()
// call) holds the slot of the node it returned last, or 0 before the first
// node, and continues with the node after it. When that node is removed or
// moved, the iterator has to continue from the node that was before it, so
// that it neither skips nor repeats nodes. Nodes inserted after its position
// are visited, nodes removed before it reaches them are not, and a node that
// is moved to the back is visited again, as a Map key that is deleted and set
// again is.
//
// To do that without the list having to know its iterators (which would
// need a FinalizationRegistry entry per iterator, for iterators that are
// dropped before they are done), every unlink (a removal or a move)
// increments a version, and while any iterator is open the list records each
// unlink in a log, as the slot that was unlinked and the slot that was before
// it. An iterator remembers the version at its last step. If the version has
// changed, it replays the log from there: each time the node it is at was
// unlinked, it moves to the node that was before it. The log is a ring that
// grows up to kMaxLog entries. An iterator that is paused while more nodes
// than that are unlinked can no longer find its position, and throws.
// The list counts its open iterators; iterators close when they are done or
// when return() is called, as for...of does on break. While an iterator that
// was dropped early is counted, unlinks keep being recorded, which costs a
// little time and up to kMaxLog * 8 bytes of memory.
const kInitialLog = 16;
const kMaxLog = 8192;
const kCleared = -1;

// Accessors for the private state of LinkedList, set in its static block.
let state;

class LinkedListIterator {
  #list;
  #kind = 0;
  #slot = 0;
  #version = 0;

  constructor(list, kind) {
    this.#list = list;
    this.#kind = kind;
    this.#version = state.open(list);
  }

  next() {
    const list = this.#list;
    if (list === undefined) {
      return { value: undefined, done: true };
    }
    let slot = this.#slot;
    const version = state.version(list);
    if (version !== this.#version) {
      slot = state.resume(list, slot, this.#version);
      this.#version = version;
    }
    slot = state.next(list, slot);
    if (slot === 0) {
      this.#list = undefined;
      state.close(list);
      return { value: undefined, done: true };
    }
    this.#slot = slot;
    let value;
    if (this.#kind === kValues) {
      value = state.value(list, slot);
    } else if (this.#kind === kKeys) {
      value = state.handle(list, slot);
    } else {
      value = [state.handle(list, slot), state.value(list, slot)];
    }
    return { value, done: false };
  }

  return() {
    const list = this.#list;
    if (list !== undefined) {
      this.#list = undefined;
      state.close(list);
    }
    return { value: undefined, done: true };
  }
}

setupIteratorClass(LinkedListIterator, 'LinkedList Iterator');

/**
 * A doubly linked list. Inserting a value returns a handle, a number that
 * names the node, and removing, moving or reading a node by its handle, or
 * inserting next to it, takes constant time.
 */
class LinkedList {
  #next;
  #prev;
  #generations;
  #values;
  #capacity = 0;
  // The slots below #used have been used; the rest have never been used.
  #used = 1;
  // The first slot of the list of free slots, linked through #next, or 0.
  #free = 0;
  #size = 0;
  // See LinkedListIterator.
  #version = 0;
  #iterators = 0;
  #log;
  #logFrom = 0;

  constructor() {
    const capacity = kInitialCapacity;
    this.#capacity = capacity;
    this.#next = new Int32Array(capacity);
    this.#prev = new Int32Array(capacity);
    this.#generations = new Int32Array(capacity);
    TypedArrayPrototypeFill(this.#generations, -1);
    this.#values = allocateArray(capacity);
  }

  /**
   * Creates a LinkedList that holds the items of an iterable, in order.
   * @param {Iterable<any>} iterable
   * @returns {LinkedList}
   */
  static from(iterable) {
    const list = new LinkedList();
    for (const value of iterable) list.push(value);
    return list;
  }

  /** @type {number} */
  get size() {
    return this.#size;
  }

  #grow() {
    const capacity = this.#capacity;
    if (capacity === kMaxCapacity) {
      throw new ERR_INVALID_STATE('The LinkedList is full');
    }
    const grown = capacity * 2;
    const next = new Int32Array(grown);
    const prev = new Int32Array(grown);
    const generations = new Int32Array(grown);
    TypedArrayPrototypeSet(next, this.#next);
    TypedArrayPrototypeSet(prev, this.#prev);
    TypedArrayPrototypeSet(generations, this.#generations);
    TypedArrayPrototypeFill(generations, -1, capacity);
    const values = this.#values;
    for (let i = 0; i < capacity; i++) ArrayPrototypePush(values, undefined);
    this.#next = next;
    this.#prev = prev;
    this.#generations = generations;
    this.#capacity = grown;
  }

  // Takes a free slot, stores value in it and links it before the node in
  // slot `before` (0 to link it at the back). Returns the new handle.
  #insert(value, before) {
    let slot = this.#free;
    if (slot !== 0) {
      this.#free = this.#next[slot];
    } else {
      if (this.#used === this.#capacity) this.#grow();
      slot = this.#used++;
    }
    const generations = this.#generations;
    const generation = ~generations[slot];
    generations[slot] = generation;
    this.#values[slot] = value;
    this.#link(slot, before);
    this.#size++;
    return generation * kStride + slot;
  }

  #unlink(slot) {
    const next = this.#next;
    const prev = this.#prev;
    const after = next[slot];
    const before = prev[slot];
    next[before] = after;
    prev[after] = before;
    const version = ++this.#version;
    if (this.#iterators !== 0) this.#record(version, slot, before);
  }

  // Records in the log that the node in slot was unlinked, and that the node
  // in slot `before` was before it.
  #record(version, slot, before) {
    let log = this.#log;
    if (log === undefined) {
      log = this.#log = new Int32Array(kInitialLog * 2);
    } else if (version - (log.length >> 1) > this.#logFrom &&
               log.length < kMaxLog * 2) {
      // The entry that would be overwritten may still be needed.
      const capacity = log.length >> 1;
      const grown = new Int32Array(log.length * 2);
      const mask = capacity - 1;
      const grownMask = capacity * 2 - 1;
      for (let v = version - capacity; v < version; v++) {
        grown[(v & grownMask) * 2] = log[(v & mask) * 2];
        grown[(v & grownMask) * 2 + 1] = log[(v & mask) * 2 + 1];
      }
      log = this.#log = grown;
    }
    const index = (version & ((log.length >> 1) - 1)) * 2;
    log[index] = slot;
    log[index + 1] = before;
  }

  // Returns the slot an iterator at slot, which last saw the list at version
  // `from`, is at now. See LinkedListIterator.
  #resume(slot, from) {
    const version = this.#version;
    const log = this.#log;
    const capacity = log === undefined ? 0 : log.length >> 1;
    if (version - from > capacity) {
      throw new ERR_INVALID_STATE(
        'The LinkedList changed too much while an iterator was paused');
    }
    const mask = capacity - 1;
    for (let v = from + 1; v <= version; v++) {
      const index = (v & mask) * 2;
      const unlinked = log[index];
      if (unlinked === slot) {
        slot = log[index + 1];
      } else if (unlinked === kCleared) {
        slot = 0;
      }
    }
    return slot;
  }

  #open() {
    if (this.#iterators++ === 0) this.#logFrom = this.#version;
    return this.#version;
  }

  #close() {
    if (--this.#iterators === 0) {
      const log = this.#log;
      if (log !== undefined && log.length > kInitialLog * 2) {
        this.#log = undefined;
      }
    }
  }

  #link(slot, before) {
    const next = this.#next;
    const prev = this.#prev;
    const after = prev[before];
    next[slot] = before;
    prev[slot] = after;
    next[after] = slot;
    prev[before] = slot;
  }

  // Unlinks the node in slot and frees the slot. Returns the node's value.
  #remove(slot) {
    this.#unlink(slot);
    const values = this.#values;
    const value = values[slot];
    values[slot] = undefined;
    const generations = this.#generations;
    generations[slot] = ~((generations[slot] + 1) & kGenerationMask);
    this.#next[slot] = this.#free;
    this.#free = slot;
    this.#size--;
    return value;
  }

  // Returns the slot that a handle names, or 0 when it does not name a node.
  #slotOf(handle) {
    if (typeof handle !== 'number') return 0;
    const slot = handle & kSlotMask;
    // A slot beyond the end reads as undefined, and fails the comparison.
    const generation = this.#generations[slot];
    if (generation * kStride + slot !== handle || generation < 0) return 0;
    return slot;
  }

  #validSlotOf(handle) {
    const slot = this.#slotOf(handle);
    if (slot === 0) throw new ERR_INVALID_ARG_VALUE('handle', handle, kNotAHandle);
    return slot;
  }

  #handleOf(slot) {
    if (slot === 0) return undefined;
    return this.#generations[slot] * kStride + slot;
  }

  /**
   * Adds a value at the back.
   * @param {any} value
   * @returns {number} The handle of the new node.
   */
  push(value) {
    return this.#insert(value, 0);
  }

  /**
   * Adds a value at the front.
   * @param {any} value
   * @returns {number} The handle of the new node.
   */
  unshift(value) {
    return this.#insert(value, this.#next[0]);
  }

  /**
   * Inserts a value before the node that handle names.
   * @param {number} handle
   * @param {any} value
   * @returns {number} The handle of the new node.
   */
  insertBefore(handle, value) {
    return this.#insert(value, this.#validSlotOf(handle));
  }

  /**
   * Inserts a value after the node that handle names.
   * @param {number} handle
   * @param {any} value
   * @returns {number} The handle of the new node.
   */
  insertAfter(handle, value) {
    return this.#insert(value, this.#next[this.#validSlotOf(handle)]);
  }

  /**
   * Removes the node at the back and returns its value.
   * @returns {any} The value, or undefined when the list is empty.
   */
  pop() {
    const slot = this.#prev[0];
    return slot === 0 ? undefined : this.#remove(slot);
  }

  /**
   * Removes the node at the front and returns its value.
   * @returns {any} The value, or undefined when the list is empty.
   */
  shift() {
    const slot = this.#next[0];
    return slot === 0 ? undefined : this.#remove(slot);
  }

  /**
   * Removes the node that handle names and returns its value.
   * @param {number} handle
   * @returns {any} The value, or undefined when handle does not name a node.
   */
  remove(handle) {
    const slot = this.#slotOf(handle);
    return slot === 0 ? undefined : this.#remove(slot);
  }

  /**
   * @param {number} handle
   * @returns {any} The value of the node that handle names, or undefined.
   */
  get(handle) {
    // Slot 0 always holds undefined.
    return this.#values[this.#slotOf(handle)];
  }

  /**
   * Replaces the value of the node that handle names.
   * @param {number} handle
   * @param {any} value
   */
  set(handle, value) {
    this.#values[this.#validSlotOf(handle)] = value;
  }

  /**
   * @param {any} handle
   * @returns {boolean} Whether handle names a node in the list.
   */
  has(handle) {
    return this.#slotOf(handle) !== 0;
  }

  /**
   * The handle of the node at the front, or undefined when the list is empty.
   * @type {number|undefined}
   */
  get first() {
    return this.#handleOf(this.#next[0]);
  }

  /**
   * The handle of the node at the back, or undefined when the list is empty.
   * @type {number|undefined}
   */
  get last() {
    return this.#handleOf(this.#prev[0]);
  }

  /**
   * @param {number} handle
   * @returns {number|undefined} The handle of the node after the node that
   *   handle names, or undefined when it is at the back.
   */
  next(handle) {
    return this.#handleOf(this.#next[this.#validSlotOf(handle)]);
  }

  /**
   * @param {number} handle
   * @returns {number|undefined} The handle of the node before the node that
   *   handle names, or undefined when it is at the front.
   */
  previous(handle) {
    return this.#handleOf(this.#prev[this.#validSlotOf(handle)]);
  }

  /**
   * Moves the node that handle names to the front. Its handle does not
   * change.
   * @param {number} handle
   */
  moveToFront(handle) {
    const slot = this.#validSlotOf(handle);
    if (this.#next[0] === slot) return;
    this.#unlink(slot);
    this.#link(slot, this.#next[0]);
  }

  /**
   * Moves the node that handle names to the back. Its handle does not
   * change.
   * @param {number} handle
   */
  moveToBack(handle) {
    const slot = this.#validSlotOf(handle);
    if (this.#prev[0] === slot) return;
    this.#unlink(slot);
    this.#link(slot, 0);
  }

  /** Removes all nodes. The handles of the removed nodes become invalid. */
  clear() {
    const next = this.#next;
    const values = this.#values;
    const generations = this.#generations;
    // Free the slots of the nodes, which takes time in proportion to the size
    // rather than to the number of slots ever used. Free slots keep their
    // generations, so the slots can be handed out again from the first one,
    // as if none had been used.
    for (let slot = next[0]; slot !== 0;) {
      const after = next[slot];
      generations[slot] = ~((generations[slot] + 1) & kGenerationMask);
      values[slot] = undefined;
      slot = after;
    }
    this.#used = 1;
    this.#free = 0;
    next[0] = 0;
    this.#prev[0] = 0;
    this.#size = 0;
    const version = ++this.#version;
    if (this.#iterators !== 0) this.#record(version, kCleared, 0);
  }

  /**
   * @returns {any[]} The values, from front to back.
   */
  toArray() {
    const next = this.#next;
    const values = this.#values;
    const array = [];
    for (let slot = next[0]; slot !== 0; slot = next[slot]) {
      ArrayPrototypePush(array, values[slot]);
    }
    return array;
  }

  /**
   * Calls callback(value, handle, list) for each node, from front to back.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    const seen = this.#open();
    try {
      this.#forEach(callback, thisArg, seen);
    } finally {
      this.#close();
    }
  }

  // The loop of forEach(), kept apart from the try...finally so that, when V8
  // optimizes the first long call on stack replacement, the optimized code
  // does not include the finally block, which has no type feedback yet and
  // would deoptimize each time it is reached.
  #forEach(callback, thisArg, seen) {
    let slot = 0;
    for (;;) {
      if (this.#version !== seen) {
        slot = this.#resume(slot, seen);
        seen = this.#version;
      }
      slot = this.#next[slot];
      if (slot === 0) return;
      FunctionPrototypeCall(callback, thisArg, this.#values[slot],
                            this.#generations[slot] * kStride + slot, this);
    }
  }

  /** @returns {Iterator<number>} The handles of the nodes. */
  keys() {
    return new LinkedListIterator(this, kKeys);
  }

  /** @returns {Iterator<any>} The values, from front to back. */
  values() {
    return new LinkedListIterator(this, kValues);
  }

  /** @returns {Iterator<[number, any]>} [handle, value] pairs. */
  entries() {
    return new LinkedListIterator(this, kEntries);
  }

  [customInspectSymbol](depth, options, inspect) {
    if (depth < 0) return options.stylize('[LinkedList]', 'special');
    const opts = {
      ...options,
      depth: options.depth == null ? null : options.depth - 1,
    };
    return `LinkedList(${this.#size}) ${inspect(this.toArray(), opts)}`;
  }

  static {
    // Not __proto__: null, which would put the object in dictionary mode,
    // where V8 cannot inline the accessors.
    state = {
      open: (list) => list.#open(),
      close: (list) => list.#close(),
      version: (list) => list.#version,
      resume: (list, slot, from) => list.#resume(slot, from),
      next: (list, slot) => list.#next[slot],
      value: (list, slot) => list.#values[slot],
      handle: (list, slot) => list.#generations[slot] * kStride + slot,
    };
  }
}

defineMethodAlias(LinkedList, SymbolIterator, 'values');
setToStringTag(LinkedList, 'LinkedList');

module.exports = {
  LinkedList,
};
