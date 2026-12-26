'use strict';

const {
  ArrayPrototypeJoin,
  ArrayPrototypePush,
  Float64Array,
  FunctionPrototypeCall,
  Int32Array,
  MathMin,
  NumberMAX_SAFE_INTEGER,
  SafeMap,
  SafeWeakRef,
  SymbolIterator,
  TypedArrayPrototypeFill,
  TypedArrayPrototypeSet,
  Uint8Array,
} = require('./internal/primordials');

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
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
  now,
} = require('./internal/util');
const {
  allocateArray,
  defineMethodAlias,
  kEntries,
  kKeys,
  kMaxPowerOfTwo,
  kValues,
  sameValueZero,
  setToStringTag,
  setupIteratorClass,
} = require('./internal/collections');

// Number of slots allocated up front, including the sentinel slot 0. The
// arrays then double as needed, up to capacity + 1 slots. Typed arrays of up
// to 64 bytes are allocated on the JavaScript heap, and larger ones take
// about 50 times as long to allocate, so the Float64Array of stamps starts
// with 8 slots.
const kInitialSlots = 8;

// Both caches store their entries the same way, as a structure of arrays
// indexed by an integer slot:
//
// - #map maps each key to its slot.
// - #keys and #values hold the key and value of each slot.
// - #next and #prev link the slots into a circular doubly-linked list, with
//   slot 0 as the sentinel: #next[0] is the head (the newest entry, or for
//   LRUCache the most recently used one) and #prev[0] is the tail. Free slots
//   are chained through #next, starting at #free.
// - #stamps holds a number that increases along the list from the tail to
//   the head: an entry gets the next value of #clock when it is added at the
//   head (or, in LRUCache, moved there), and 0 when it is removed. Iterators
//   use it to tell whether a slot still holds the entry they saw, and which
//   entries they have already visited (see CacheIterator).
// - #expires, allocated the first time a ttl is used, holds the time at which
//   each entry expires, or 0 for an entry that does not expire. With
//   ttlUnit: 'generations', the time is the generation of the cache.
// - #weights, allocated only for a cache with a maxWeight, holds the weight
//   that was measured when the value of each entry was set. The same number is
//   subtracted from #weight when the entry is removed, so the total is right
//   even if the value has changed since. The weights are integers and #weight
//   is at most maxWeight, so the total is exact.
// - SieveCache also has a visited bit per slot in #visited.

function validateTtl(ttl, name, generations) {
  if (typeof ttl !== 'number') {
    throw new ERR_INVALID_ARG_TYPE(name, 'number', ttl);
  }
  if (generations && ttl !== Infinity) {
    validateInteger(ttl, name, 1);
  } else if (!(ttl > 0)) {
    throw new ERR_OUT_OF_RANGE(name, '> 0', ttl);
  }
}

function validateCacheOptions(options) {
  validateObject(options, 'options');
  const {
    maxWeight,
    weigh,
    // Without a maxWeight, there is no default.
    capacity = maxWeight === undefined ? undefined : kMaxPowerOfTwo,
    ttl = Infinity,
    ttlUnit = 'milliseconds',
    advanceEvery,
    weakCapacity = 0,
    onEvict,
  } = options;
  validateInteger(capacity, 'options.capacity', 1, kMaxPowerOfTwo);
  if (maxWeight !== undefined || weigh !== undefined) {
    validateInteger(maxWeight, 'options.maxWeight', 1);
    validateFunction(weigh, 'options.weigh');
  }
  validateOneOf(ttlUnit, 'options.ttlUnit', ['milliseconds', 'generations']);
  const generations = ttlUnit === 'generations';
  validateTtl(ttl, 'options.ttl', generations);
  if (advanceEvery !== undefined) {
    validateInteger(advanceEvery, 'options.advanceEvery', 1);
    if (!generations) {
      throw new ERR_INVALID_ARG_VALUE(
        'options.advanceEvery', advanceEvery,
        "requires options.ttlUnit to be 'generations'");
    }
  }
  validateInteger(weakCapacity, 'options.weakCapacity', 0, kMaxPowerOfTwo);
  if (onEvict !== undefined) validateFunction(onEvict, 'options.onEvict');
  return {
    capacity,
    maxWeight,
    weigh,
    ttl,
    generations,
    advanceEvery,
    weakCapacity,
    onEvict,
  };
}

// Returns the ttl given to set(), or the default ttl of the cache.
function resolveTtl(options, ttl, generations) {
  if (options === undefined) return ttl;
  validateObject(options, 'options');
  const entryTtl = options.ttl;
  if (entryTtl === undefined) return ttl;
  validateTtl(entryTtl, 'options.ttl', generations);
  return entryTtl;
}

function measureWeight(weigh, value, key) {
  const weight = FunctionPrototypeCall(weigh, undefined, value, key);
  validateInteger(weight, 'weight', 0);
  return weight;
}

function advanceGeneration(generation, count) {
  validateInteger(count, 'count', 1, NumberMAX_SAFE_INTEGER - generation);
  return generation + count;
}

function callOnEvict(onEvict, keys, values, reason) {
  for (let i = 0; i < keys.length; i++) {
    FunctionPrototypeCall(onEvict, undefined, values[i], keys[i], reason);
  }
}

// The entries that one call to set() removes, in order, when their reasons can
// differ. As in callOnEvict(), when onEvict throws, it is not called for the
// entries after that.
class RemovedEntries {
  keys = [];
  values = [];
  reasons = [];

  add(value, key, reason) {
    ArrayPrototypePush(this.keys, key);
    ArrayPrototypePush(this.values, value);
    ArrayPrototypePush(this.reasons, reason);
  }

  report(onEvict) {
    const { keys, values, reasons } = this;
    for (let i = 0; i < keys.length; i++) {
      FunctionPrototypeCall(onEvict, undefined, values[i], keys[i], reasons[i]);
    }
  }
}

// The entries that a cache with a weakCapacity has evicted, with a WeakRef to
// each value, so that get() can revive an entry whose value is still alive. A
// key is never both in here and in the cache itself.
//
// At most `capacity` entries are kept, and the one that was evicted first is
// dropped to make room. This bounds the memory taken by the keys and by the
// WeakRefs of values that have been collected, without a FinalizationRegistry,
// which takes longer to register a value with than creating the WeakRef does.
class EvictedEntries {
  #map = new SafeMap();
  #capacity = 0;
  // The iterator is live, and new entries are added after it. As each key that
  // it returns is deleted, it always returns the oldest key next. A new iterator
  // for each would have to skip all the entries that were deleted before.
  #oldest = this.#map.keys();

  constructor(capacity) {
    this.#capacity = capacity;
  }

  get capacity() {
    return this.#capacity;
  }

  add(key, value, expires, weight) {
    const map = this.#map;
    // The map is not empty, so the iterator is not done, now or later.
    if (map.size === this.#capacity) map.delete(this.#oldest.next().value);
    map.set(key, { ref: new SafeWeakRef(value), expires, weight });
  }

  get(key) {
    return this.#map.get(key);
  }

  delete(key) {
    return this.#map.delete(key);
  }

  clear() {
    this.#map.clear();
  }

  // Drops the entries that can't be revived.
  prune(now) {
    const map = this.#map;
    for (const { 0: key, 1: { ref, expires } } of map) {
      if ((expires !== 0 && expires <= now) || ref.deref() === undefined) {
        map.delete(key);
      }
    }
  }
}

function isWeakTarget(value) {
  return (typeof value === 'object' && value !== null) ||
    typeof value === 'function';
}

// Formats the entries that have not expired, up to options.maxArrayLength of
// them, as util.inspect() formats a Map.
function inspectCache(name, size, cache, state, depth, options, inspect) {
  if (depth < 0) return options.stylize(`[${name}]`, 'special');
  const opts = {
    ...options,
    depth: options.depth == null ? null : options.depth - 1,
  };
  const max = options.maxArrayLength ?? 100;
  const output = [];
  const iterator = new CacheIterator(cache, state, kEntries);
  let count = 0;
  let slot;
  while ((slot = iteratorAdvance(iterator)) !== 0) {
    if (count++ >= max) continue;
    const key = inspect(state.key(cache, slot), opts);
    const value = inspect(state.value(cache, slot), opts);
    ArrayPrototypePush(output, `${key} => ${value}`);
  }
  if (count === 0) return `${name}(${size}) {}`;
  if (count > max) {
    const more = count - max;
    ArrayPrototypePush(output, `... ${more} more item${more > 1 ? 's' : ''}`);
  }
  return `${name}(${size}) { ${ArrayPrototypeJoin(output, ', ')} }`;
}

// Iteration follows the rules for Map iterators as far as the order of each
// cache allows. An iterator walks the list in one direction: LRUCache from
// the head (most recently used) to the tail, SieveCache from the tail
// (oldest) to the head. In that direction, stamps decrease (LRUCache) or
// increase (SieveCache), so the entries that the iterator has not visited yet
// are exactly those whose stamp is past the stamp of the entry it returned
// last. `sign` turns both into increasing order.
//
// The iterator remembers the slot it returned last and the slot after it,
// with their stamps. When the next slot still holds the same entry, it is the
// next entry to visit, because entries are only ever added at the head (so
// nothing can be added between the two). Otherwise, when the last slot still
// holds the same entry, the next entry is the one after it. Only when both
// were removed (or moved) does the iterator search for the first entry that
// it has not visited, from the far end of the list, which visits only
// entries that it has not visited yet.
//
// Expired entries are skipped, but not removed: iterating never changes the
// cache.
let iteratorAdvance;

class CacheIterator {
  #cache;
  #state;
  #kind = 0;
  // Slot 0 is the sentinel, whose stamp is always 0, so before the first
  // call to next() the iterator continues after the sentinel.
  #last = 0;
  #lastStamp = 0;
  #ahead = 0;
  #aheadStamp = 0;
  #bound = -Infinity;

  constructor(cache, state, kind) {
    this.#cache = cache;
    this.#state = state;
    this.#kind = kind;
  }

  // Returns the slot of the next entry, or 0 when the iterator is done.
  #advance() {
    const cache = this.#cache;
    if (cache === undefined) return 0;
    const state = this.#state;
    const sign = state.sign;
    for (;;) {
      const stamps = state.stamps(cache);
      const step = state.step(cache);
      const ahead = this.#ahead;
      let slot;
      if (ahead !== 0 && stamps[ahead] === this.#aheadStamp) {
        slot = ahead;
      } else if (stamps[this.#last] === this.#lastStamp) {
        slot = step[this.#last];
      } else {
        const back = state.back(cache);
        const bound = this.#bound;
        slot = 0;
        for (let x = back[0]; x !== 0 && sign * stamps[x] > bound; x = back[x]) {
          slot = x;
        }
      }
      if (slot === 0) {
        this.#cache = undefined;
        return 0;
      }
      const stamp = stamps[slot];
      this.#last = slot;
      this.#lastStamp = stamp;
      this.#bound = sign * stamp;
      const next = step[slot];
      this.#ahead = next;
      this.#aheadStamp = stamps[next];
      if (!state.expired(cache, slot)) return slot;
    }
  }

  /**
   * @returns {{ value: any, done: boolean }}
   */
  next() {
    const slot = this.#advance();
    if (slot === 0) return { value: undefined, done: true };
    const cache = this.#cache;
    const state = this.#state;
    let value;
    if (this.#kind === kKeys) {
      value = state.key(cache, slot);
    } else if (this.#kind === kValues) {
      value = state.value(cache, slot);
    } else {
      value = [state.key(cache, slot), state.value(cache, slot)];
    }
    return { value, done: false };
  }

  static {
    iteratorAdvance = (iterator) => iterator.#advance();
  }
}

setupIteratorClass(CacheIterator, 'Cache Iterator');

// Accessors for the private state of each class, set in their static blocks.
let lruCacheState;
let sieveCacheState;

/**
 * A map with a bounded number of entries, a bounded total weight, or both.
 * When it is full, adding an entry removes the least recently used ones.
 */
class LRUCache {
  #map = new SafeMap();
  #keys;
  #values;
  #next;
  #prev;
  #stamps;
  #expires;
  #clock = 0;
  #free = 0;
  // The highest slot that has been used since the cache was last cleared.
  #used = 0;
  #size = 0;
  #capacity = 0;
  #ttl = 0;
  // Whether a ttl is a number of generations, rather than of milliseconds.
  #generations = false;
  #generation = 0;
  // The number of changes in each generation, or 0 when only advance() starts
  // a new one, and the number of changes in this generation so far.
  #advanceEvery = 0;
  #changes = 0;
  #onEvict;
  // Only for a cache with a maxWeight.
  #weigh;
  #weights;
  #maxWeight;
  #weight = 0;
  // Only for a cache with a weakCapacity.
  #evicted;

  /**
   * @param {{
   *   capacity?: number,
   *   maxWeight?: number,
   *   weigh?: (value: any, key: any) => number,
   *   ttl?: number,
   *   ttlUnit?: 'milliseconds' | 'generations',
   *   advanceEvery?: number,
   *   weakCapacity?: number,
   *   onEvict?: (value: any, key: any, reason: string) => void,
   * }} options
   */
  constructor(options) {
    const {
      capacity,
      maxWeight,
      weigh,
      ttl,
      generations,
      advanceEvery,
      weakCapacity,
      onEvict,
    } = validateCacheOptions(options);
    this.#capacity = capacity;
    this.#ttl = ttl;
    this.#generations = generations;
    if (advanceEvery !== undefined) this.#advanceEvery = advanceEvery;
    this.#onEvict = onEvict;
    const slots = MathMin(capacity + 1, kInitialSlots);
    this.#keys = allocateArray(slots);
    this.#values = allocateArray(slots);
    this.#next = new Int32Array(slots);
    this.#prev = new Int32Array(slots);
    this.#stamps = new Float64Array(slots);
    if (ttl !== Infinity) this.#expires = new Float64Array(slots);
    if (weigh !== undefined) {
      this.#weigh = weigh;
      this.#weights = new Float64Array(slots);
      this.#maxWeight = maxWeight;
    }
    if (weakCapacity !== 0) this.#evicted = new EvictedEntries(weakCapacity);
  }

  /**
   * The number of entries, including expired entries that have not been
   * removed yet.
   * @type {number}
   */
  get size() {
    return this.#size;
  }

  /**
   * The maximum number of entries.
   * @type {number}
   */
  get capacity() {
    return this.#capacity;
  }

  /**
   * The total weight of the entries, including expired entries that have not
   * been removed yet, or 0 without a maxWeight.
   * @type {number}
   */
  get weight() {
    return this.#weight;
  }

  /**
   * The maximum total weight of the entries.
   * @type {number|undefined}
   */
  get maxWeight() {
    return this.#maxWeight;
  }

  /**
   * The maximum number of evicted entries that can be revived.
   * @type {number}
   */
  get weakCapacity() {
    return this.#evicted === undefined ? 0 : this.#evicted.capacity;
  }

  /**
   * How many generations the cache has advanced.
   * @type {number}
   */
  get generation() {
    return this.#generation;
  }

  /**
   * Starts a new generation. Entries whose ttl has passed are expired, but are
   * not removed until they are found, as with a ttl in milliseconds.
   * @param {number} [count] The number of generations to advance.
   * @returns {number} The new generation.
   */
  advance(count = 1) {
    if (!this.#generations) {
      throw new ERR_INVALID_STATE(
        "advance() requires the ttlUnit option to be 'generations'");
    }
    this.#generation = advanceGeneration(this.#generation, count);
    this.#changes = 0;
    return this.#generation;
  }

  // Counts a change to the cache. The first change after a generation is
  // complete starts the next one, rather than the last change of a generation.
  // Otherwise, an entry could have expired by the time that set() returns.
  #countChange() {
    if (this.#changes === this.#advanceEvery) {
      this.#generation++;
      this.#changes = 0;
    }
    this.#changes++;
  }

  #grow() {
    const length = this.#next.length;
    const slots = MathMin(length * 2, this.#capacity + 1);
    const keys = this.#keys;
    const values = this.#values;
    for (let i = length; i < slots; i++) {
      ArrayPrototypePush(keys, undefined);
      ArrayPrototypePush(values, undefined);
    }
    const next = new Int32Array(slots);
    TypedArrayPrototypeSet(next, this.#next);
    this.#next = next;
    const prev = new Int32Array(slots);
    TypedArrayPrototypeSet(prev, this.#prev);
    this.#prev = prev;
    const stamps = new Float64Array(slots);
    TypedArrayPrototypeSet(stamps, this.#stamps);
    this.#stamps = stamps;
    if (this.#expires !== undefined) {
      const expires = new Float64Array(slots);
      TypedArrayPrototypeSet(expires, this.#expires);
      this.#expires = expires;
    }
    if (this.#weights !== undefined) {
      const weights = new Float64Array(slots);
      TypedArrayPrototypeSet(weights, this.#weights);
      this.#weights = weights;
    }
  }

  // The time that expiry is measured in.
  #now() {
    return this.#generations ? this.#generation : now();
  }

  #setExpiry(slot, ttl) {
    let expires = this.#expires;
    if (ttl === Infinity) {
      if (expires !== undefined) expires[slot] = 0;
      return;
    }
    if (expires === undefined) {
      expires = this.#expires = new Float64Array(this.#next.length);
    }
    expires[slot] = this.#now() + ttl;
  }

  #isExpired(slot) {
    const expires = this.#expires;
    if (expires === undefined) return false;
    const time = expires[slot];
    return time !== 0 && time <= this.#now();
  }

  // Unlinks an entry and frees its slot.
  #remove(slot) {
    const keys = this.#keys;
    const values = this.#values;
    const next = this.#next;
    const prev = this.#prev;
    this.#map.delete(keys[slot]);
    const after = next[slot];
    const before = prev[slot];
    next[before] = after;
    prev[after] = before;
    keys[slot] = undefined;
    values[slot] = undefined;
    this.#stamps[slot] = 0;
    if (this.#expires !== undefined) this.#expires[slot] = 0;
    if (this.#weights !== undefined) {
      this.#weight -= this.#weights[slot];
      this.#weights[slot] = 0;
    }
    next[slot] = this.#free;
    this.#free = slot;
    this.#size--;
  }

  // Removes an expired entry and calls onEvict.
  #expire(slot) {
    const key = this.#keys[slot];
    const value = this.#values[slot];
    this.#remove(slot);
    if (this.#onEvict !== undefined) {
      FunctionPrototypeCall(this.#onEvict, undefined, value, key, 'expire');
    }
  }

  #moveToFront(slot) {
    const next = this.#next;
    const prev = this.#prev;
    const after = next[slot];
    const before = prev[slot];
    next[before] = after;
    prev[after] = before;
    const head = next[0];
    next[slot] = head;
    prev[head] = slot;
    prev[slot] = 0;
    next[0] = slot;
    this.#stamps[slot] = ++this.#clock;
  }

  /**
   * Returns the value of an entry and marks it as the most recently used. An
   * evicted entry whose value is still alive is added to the cache again.
   * @param {any} key
   * @returns {any} The value, or undefined when there is no such entry.
   */
  get(key) {
    const slot = this.#map.get(key);
    if (slot === undefined) return this.#revive(key);
    if (this.#expires !== undefined && this.#isExpired(slot)) {
      this.#expire(slot);
      return undefined;
    }
    if (this.#next[0] !== slot) this.#moveToFront(slot);
    return this.#values[slot];
  }

  /**
   * Returns the value of an entry without marking it as used.
   * @param {any} key
   * @returns {any} The value, or undefined when there is no such entry.
   */
  peek(key) {
    const slot = this.#map.get(key);
    if (slot === undefined) return this.#findEvicted(key)?.ref.deref();
    if (this.#expires !== undefined && this.#isExpired(slot)) {
      this.#expire(slot);
      return undefined;
    }
    return this.#values[slot];
  }

  /**
   * Returns whether the cache has an entry for a key, without marking it as
   * used.
   * @param {any} key
   * @returns {boolean}
   */
  has(key) {
    const slot = this.#map.get(key);
    if (slot === undefined) return this.#findEvicted(key) !== undefined;
    if (this.#expires !== undefined && this.#isExpired(slot)) {
      this.#expire(slot);
      return false;
    }
    return true;
  }

  /**
   * Adds or replaces an entry and marks it as the most recently used. When
   * the cache is full, the least recently used entries are removed first. A
   * value that weighs more than maxWeight is not stored.
   * @param {any} key
   * @param {any} value
   * @param {{ ttl?: number }} [options]
   * @returns {LRUCache}
   */
  set(key, value, options) {
    if (this.#weigh !== undefined) {
      return this.#setWeighted(key, value, options);
    }
    const ttl = resolveTtl(options, this.#ttl, this.#generations);
    if (this.#advanceEvery !== 0) this.#countChange();
    if (key === 0) key = 0;  // Normalize -0, as Map does.
    const slot = this.#map.get(key);
    if (slot !== undefined &&
        (this.#expires === undefined || !this.#isExpired(slot))) {
      const old = this.#values[slot];
      this.#values[slot] = value;
      this.#setExpiry(slot, ttl);
      if (this.#next[0] !== slot) this.#moveToFront(slot);
      if (this.#onEvict !== undefined && !sameValueZero(old, value)) {
        FunctionPrototypeCall(this.#onEvict, undefined, old, key, 'set');
      }
      return this;
    }
    return this.#setNew(slot, key, value, ttl);
  }

  // The part of set() for a key without an entry, or, when slot is not
  // undefined, with an expired one. It is separate because V8 does not inline
  // functions of more than 460 bytes of bytecode, which would make replacing the
  // value of an entry about 30% slower.
  #setNew(slot, key, value, ttl) {
    if (this.#evicted !== undefined) this.#evicted.delete(key);
    let evictedKey;
    let evictedValue;
    let reason;
    if (slot !== undefined) {
      evictedKey = key;
      evictedValue = this.#values[slot];
      reason = 'expire';
      this.#remove(slot);
    } else if (this.#size === this.#capacity) {
      const tail = this.#prev[0];
      evictedKey = this.#keys[tail];
      evictedValue = this.#values[tail];
      reason = this.#removeEvicted(tail);
    }
    this.#add(key, value, ttl);
    if (reason !== undefined && this.#onEvict !== undefined) {
      FunctionPrototypeCall(this.#onEvict, undefined,
                            evictedValue, evictedKey, reason);
    }
    return this;
  }

  // Adds an entry at the head. There must be room for it.
  #add(key, value, ttl) {
    let slot = this.#free;
    if (slot !== 0) {
      this.#free = this.#next[slot];
    } else {
      slot = ++this.#used;
      if (slot === this.#next.length) this.#grow();
    }
    this.#keys[slot] = key;
    this.#values[slot] = value;
    this.#map.set(key, slot);
    const next = this.#next;
    const head = next[0];
    next[slot] = head;
    this.#prev[head] = slot;
    this.#prev[slot] = 0;
    next[0] = slot;
    this.#stamps[slot] = ++this.#clock;
    this.#setExpiry(slot, ttl);
    this.#size++;
    return slot;
  }

  // Evicts the least recently used entry.
  #evict(removed) {
    const slot = this.#prev[0];
    const key = this.#keys[slot];
    const value = this.#values[slot];
    const reason = this.#removeEvicted(slot);
    removed?.add(value, key, reason);
  }

  // Removes the entry that is evicted, and keeps it to be revived when it can
  // be. Returns the reason to report.
  #removeEvicted(slot) {
    if (this.#isExpired(slot)) {
      this.#remove(slot);
      return 'expire';
    }
    if (this.#evicted !== undefined) {
      const value = this.#values[slot];
      if (isWeakTarget(value)) {
        const expires = this.#expires === undefined ? 0 : this.#expires[slot];
        const weight = this.#weights === undefined ? 0 : this.#weights[slot];
        this.#evicted.add(this.#keys[slot], value, expires, weight);
      }
    }
    this.#remove(slot);
    return 'evict';
  }

  // Returns the record of an evicted entry that can be revived. Its WeakRef
  // then keeps returning the value until the current job ends.
  #findEvicted(key) {
    const entry = this.#evicted?.get(key);
    if (entry === undefined) return undefined;
    if ((entry.expires !== 0 && entry.expires <= this.#now()) ||
        entry.ref.deref() === undefined) {
      this.#evicted.delete(key);
      return undefined;
    }
    return entry;
  }

  // Adds an evicted entry to the cache again, with the weight that was measured
  // and the expiry that was set when it was added first.
  #revive(key) {
    const entry = this.#findEvicted(key);
    if (entry === undefined) return undefined;
    if (key === 0) key = 0;  // Normalize -0, as Map does.
    const { ref, expires, weight } = entry;
    const value = ref.deref();
    this.#evicted.delete(key);
    const onEvict = this.#onEvict;
    const removed = onEvict === undefined ? undefined : new RemovedEntries();
    const weights = this.#weights;
    while (this.#size === this.#capacity ||
           (weights !== undefined && this.#weight > this.#maxWeight - weight)) {
      this.#evict(removed);
    }
    const slot = this.#add(key, value, Infinity);
    if (expires !== 0) this.#expires[slot] = expires;
    if (weights !== undefined) {
      // Adding the entry can have replaced the array.
      this.#weights[slot] = weight;
      this.#weight += weight;
    }
    removed?.report(onEvict);
    return value;
  }

  // set() for a cache with a maxWeight, where one call can remove several
  // entries.
  #setWeighted(key, value, options) {
    const ttl = resolveTtl(options, this.#ttl, this.#generations);
    if (key === 0) key = 0;  // Normalize -0, as Map does.
    // The getters of options and weigh() can use the cache, so they are called
    // before it is read. From here on, nothing calls into user code until the
    // cache has been fully updated.
    const weight = measureWeight(this.#weigh, value, key);
    if (this.#advanceEvery !== 0) this.#countChange();
    if (this.#evicted !== undefined) this.#evicted.delete(key);
    const fits = weight <= this.#maxWeight;
    // The total weight that the other entries can have. Comparing with this,
    // rather than adding weight to the total, can't exceed the safe integers.
    const room = this.#maxWeight - weight;
    const onEvict = this.#onEvict;
    const removed = onEvict === undefined ? undefined : new RemovedEntries();
    let slot = this.#map.get(key);
    if (slot !== undefined) {
      const old = this.#values[slot];
      const expired = this.#isExpired(slot);
      if (expired) {
        removed?.add(old, key, 'expire');
      } else if (!sameValueZero(old, value)) {
        removed?.add(old, key, 'set');
      }
      if (expired || !fits) {
        this.#remove(slot);
        slot = undefined;
      }
    }
    if (!fits) {
      // Evicting the other entries would not make enough room.
      removed?.add(value, key, 'evict');
    } else if (slot === undefined) {
      while (this.#size === this.#capacity || this.#weight > room) {
        this.#evict(removed);
      }
      slot = this.#add(key, value, ttl);
      this.#weights[slot] = weight;
      this.#weight += weight;
    } else {
      this.#values[slot] = value;
      this.#setExpiry(slot, ttl);
      if (this.#next[0] !== slot) this.#moveToFront(slot);
      // The entry is at the front, so it is not evicted: once all others are
      // removed, the weight of the others is 0.
      this.#weight -= this.#weights[slot];
      this.#weights[slot] = 0;
      while (this.#weight > room) this.#evict(removed);
      this.#weights[slot] = weight;
      this.#weight += weight;
    }
    removed?.report(onEvict);
    return this;
  }

  /**
   * Removes an entry.
   * @param {any} key
   * @returns {boolean} Whether an entry that had not expired was removed.
   */
  delete(key) {
    const slot = this.#map.get(key);
    if (slot === undefined) {
      const found = this.#findEvicted(key) !== undefined;
      if (found) this.#evicted.delete(key);
      return found;
    }
    if (this.#expires !== undefined && this.#isExpired(slot)) {
      this.#expire(slot);
      return false;
    }
    const value = this.#values[slot];
    key = this.#keys[slot];
    this.#remove(slot);
    if (this.#advanceEvery !== 0) this.#countChange();
    if (this.#onEvict !== undefined) {
      FunctionPrototypeCall(this.#onEvict, undefined, value, key, 'delete');
    }
    return true;
  }

  /** Removes all entries. */
  clear() {
    this.#evicted?.clear();
    if (this.#size === 0) return;
    const onEvict = this.#onEvict;
    let keys;
    let values;
    if (onEvict !== undefined) {
      keys = [];
      values = [];
      const next = this.#next;
      for (let slot = next[0]; slot !== 0; slot = next[slot]) {
        ArrayPrototypePush(keys, this.#keys[slot]);
        ArrayPrototypePush(values, this.#values[slot]);
      }
    }
    this.#reset();
    if (this.#advanceEvery !== 0) this.#countChange();
    if (onEvict !== undefined) callOnEvict(onEvict, keys, values, 'clear');
  }

  #reset() {
    const used = this.#used;
    const keys = this.#keys;
    const values = this.#values;
    for (let slot = 1; slot <= used; slot++) {
      keys[slot] = undefined;
      values[slot] = undefined;
    }
    // Slots after used are still clear.
    TypedArrayPrototypeFill(this.#stamps, 0, 0, used + 1);
    if (this.#expires !== undefined) {
      TypedArrayPrototypeFill(this.#expires, 0, 0, used + 1);
    }
    if (this.#weights !== undefined) {
      TypedArrayPrototypeFill(this.#weights, 0, 0, used + 1);
      this.#weight = 0;
    }
    this.#map.clear();
    this.#next[0] = 0;
    this.#prev[0] = 0;
    this.#free = 0;
    this.#used = 0;
    this.#size = 0;
  }

  /**
   * Removes all expired entries.
   * @returns {number} The number of entries removed.
   */
  prune() {
    this.#evicted?.prune(this.#now());
    const expires = this.#expires;
    if (expires === undefined || this.#size === 0) return 0;
    const time = this.#now();
    const next = this.#next;
    const onEvict = this.#onEvict;
    const keys = [];
    const values = [];
    let count = 0;
    for (let slot = next[0]; slot !== 0;) {
      const after = next[slot];
      const expiry = expires[slot];
      if (expiry !== 0 && expiry <= time) {
        if (onEvict !== undefined) {
          ArrayPrototypePush(keys, this.#keys[slot]);
          ArrayPrototypePush(values, this.#values[slot]);
        }
        this.#remove(slot);
        count++;
      }
      slot = after;
    }
    if (onEvict !== undefined) callOnEvict(onEvict, keys, values, 'expire');
    return count;
  }

  /**
   * Calls callback(value, key, cache) for each entry, from the most to the
   * least recently used. Does not mark the entries as used.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    const iterator = new CacheIterator(this, lruCacheState, kEntries);
    let slot;
    while ((slot = iteratorAdvance(iterator)) !== 0) {
      FunctionPrototypeCall(callback, thisArg,
                            this.#values[slot], this.#keys[slot], this);
    }
  }

  /** @returns {Iterator<any>} The keys, from most to least recently used. */
  keys() {
    return new CacheIterator(this, lruCacheState, kKeys);
  }

  /** @returns {Iterator<any>} The values, from most to least recently used. */
  values() {
    return new CacheIterator(this, lruCacheState, kValues);
  }

  /**
   * @returns {Iterator<[any, any]>} [key, value] pairs, from most to least
   *   recently used.
   */
  entries() {
    return new CacheIterator(this, lruCacheState, kEntries);
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectCache('LRUCache', this.#size, this, lruCacheState,
                        depth, options, inspect);
  }

  static {
    // Not __proto__: null, which would put the object in dictionary mode,
    // where V8 cannot inline the accessors.
    lruCacheState = {
      sign: -1,
      step: (cache) => cache.#next,
      back: (cache) => cache.#prev,
      stamps: (cache) => cache.#stamps,
      key: (cache, slot) => cache.#keys[slot],
      value: (cache, slot) => cache.#values[slot],
      expired: (cache, slot) => cache.#isExpired(slot),
    };
  }
}

defineMethodAlias(LRUCache, SymbolIterator, 'entries');
setToStringTag(LRUCache, 'LRUCache');

/**
 * A map with a bounded number of entries, a bounded total weight, or both,
 * that uses the SIEVE eviction algorithm. Entries are kept in insertion order
 * with a visited bit each. A hit only sets the bit. When the cache is full, a hand moves from the oldest
 * entry towards the newest, clearing set bits, and removes the first entry
 * whose bit is not set. The hand stays where it stopped for the next
 * eviction, and starts again from the oldest entry when it passes the newest.
 */
class SieveCache {
  #map = new SafeMap();
  #keys;
  #values;
  #next;
  #prev;
  #stamps;
  #visited;
  #expires;
  #clock = 0;
  #free = 0;
  #used = 0;
  #size = 0;
  // The next slot that the hand examines, or 0 to start at the tail.
  #hand = 0;
  #capacity = 0;
  #ttl = 0;
  // Whether a ttl is a number of generations, rather than of milliseconds.
  #generations = false;
  #generation = 0;
  // The number of changes in each generation, or 0 when only advance() starts
  // a new one, and the number of changes in this generation so far.
  #advanceEvery = 0;
  #changes = 0;
  #onEvict;
  // Only for a cache with a maxWeight.
  #weigh;
  #weights;
  #maxWeight;
  #weight = 0;
  // Only for a cache with a weakCapacity.
  #evicted;

  /**
   * @param {{
   *   capacity?: number,
   *   maxWeight?: number,
   *   weigh?: (value: any, key: any) => number,
   *   ttl?: number,
   *   ttlUnit?: 'milliseconds' | 'generations',
   *   advanceEvery?: number,
   *   weakCapacity?: number,
   *   onEvict?: (value: any, key: any, reason: string) => void,
   * }} options
   */
  constructor(options) {
    const {
      capacity,
      maxWeight,
      weigh,
      ttl,
      generations,
      advanceEvery,
      weakCapacity,
      onEvict,
    } = validateCacheOptions(options);
    this.#capacity = capacity;
    this.#ttl = ttl;
    this.#generations = generations;
    if (advanceEvery !== undefined) this.#advanceEvery = advanceEvery;
    this.#onEvict = onEvict;
    const slots = MathMin(capacity + 1, kInitialSlots);
    this.#keys = allocateArray(slots);
    this.#values = allocateArray(slots);
    this.#next = new Int32Array(slots);
    this.#prev = new Int32Array(slots);
    this.#stamps = new Float64Array(slots);
    this.#visited = new Uint8Array(slots);
    if (ttl !== Infinity) this.#expires = new Float64Array(slots);
    if (weigh !== undefined) {
      this.#weigh = weigh;
      this.#weights = new Float64Array(slots);
      this.#maxWeight = maxWeight;
    }
    if (weakCapacity !== 0) this.#evicted = new EvictedEntries(weakCapacity);
  }

  /**
   * The number of entries, including expired entries that have not been
   * removed yet.
   * @type {number}
   */
  get size() {
    return this.#size;
  }

  /**
   * The maximum number of entries.
   * @type {number}
   */
  get capacity() {
    return this.#capacity;
  }

  /**
   * The total weight of the entries, including expired entries that have not
   * been removed yet, or 0 without a maxWeight.
   * @type {number}
   */
  get weight() {
    return this.#weight;
  }

  /**
   * The maximum total weight of the entries.
   * @type {number|undefined}
   */
  get maxWeight() {
    return this.#maxWeight;
  }

  /**
   * The maximum number of evicted entries that can be revived.
   * @type {number}
   */
  get weakCapacity() {
    return this.#evicted === undefined ? 0 : this.#evicted.capacity;
  }

  /**
   * How many generations the cache has advanced.
   * @type {number}
   */
  get generation() {
    return this.#generation;
  }

  /**
   * Starts a new generation. Entries whose ttl has passed are expired, but are
   * not removed until they are found, as with a ttl in milliseconds.
   * @param {number} [count] The number of generations to advance.
   * @returns {number} The new generation.
   */
  advance(count = 1) {
    if (!this.#generations) {
      throw new ERR_INVALID_STATE(
        "advance() requires the ttlUnit option to be 'generations'");
    }
    this.#generation = advanceGeneration(this.#generation, count);
    this.#changes = 0;
    return this.#generation;
  }

  // Counts a change to the cache. The first change after a generation is
  // complete starts the next one, rather than the last change of a generation.
  // Otherwise, an entry could have expired by the time that set() returns.
  #countChange() {
    if (this.#changes === this.#advanceEvery) {
      this.#generation++;
      this.#changes = 0;
    }
    this.#changes++;
  }

  #grow() {
    const length = this.#next.length;
    const slots = MathMin(length * 2, this.#capacity + 1);
    const keys = this.#keys;
    const values = this.#values;
    for (let i = length; i < slots; i++) {
      ArrayPrototypePush(keys, undefined);
      ArrayPrototypePush(values, undefined);
    }
    const next = new Int32Array(slots);
    TypedArrayPrototypeSet(next, this.#next);
    this.#next = next;
    const prev = new Int32Array(slots);
    TypedArrayPrototypeSet(prev, this.#prev);
    this.#prev = prev;
    const stamps = new Float64Array(slots);
    TypedArrayPrototypeSet(stamps, this.#stamps);
    this.#stamps = stamps;
    const visited = new Uint8Array(slots);
    TypedArrayPrototypeSet(visited, this.#visited);
    this.#visited = visited;
    if (this.#expires !== undefined) {
      const expires = new Float64Array(slots);
      TypedArrayPrototypeSet(expires, this.#expires);
      this.#expires = expires;
    }
    if (this.#weights !== undefined) {
      const weights = new Float64Array(slots);
      TypedArrayPrototypeSet(weights, this.#weights);
      this.#weights = weights;
    }
  }

  // The time that expiry is measured in.
  #now() {
    return this.#generations ? this.#generation : now();
  }

  #setExpiry(slot, ttl) {
    let expires = this.#expires;
    if (ttl === Infinity) {
      if (expires !== undefined) expires[slot] = 0;
      return;
    }
    if (expires === undefined) {
      expires = this.#expires = new Float64Array(this.#next.length);
    }
    expires[slot] = this.#now() + ttl;
  }

  #isExpired(slot) {
    const expires = this.#expires;
    if (expires === undefined) return false;
    const time = expires[slot];
    return time !== 0 && time <= this.#now();
  }

  #remove(slot) {
    const keys = this.#keys;
    const values = this.#values;
    const next = this.#next;
    const prev = this.#prev;
    this.#map.delete(keys[slot]);
    const after = next[slot];
    const before = prev[slot];
    next[before] = after;
    prev[after] = before;
    // The hand moves on to the next newer entry.
    if (this.#hand === slot) this.#hand = before;
    keys[slot] = undefined;
    values[slot] = undefined;
    this.#stamps[slot] = 0;
    this.#visited[slot] = 0;
    if (this.#expires !== undefined) this.#expires[slot] = 0;
    if (this.#weights !== undefined) {
      this.#weight -= this.#weights[slot];
      this.#weights[slot] = 0;
    }
    next[slot] = this.#free;
    this.#free = slot;
    this.#size--;
  }

  #expire(slot) {
    const key = this.#keys[slot];
    const value = this.#values[slot];
    this.#remove(slot);
    if (this.#onEvict !== undefined) {
      FunctionPrototypeCall(this.#onEvict, undefined, value, key, 'expire');
    }
  }

  // Moves the hand to the entry to evict and returns its slot. The hand passes
  // the entry at the slot keep, which is 0 when any entry can be evicted.
  #sieve(keep) {
    const prev = this.#prev;
    const visited = this.#visited;
    let hand = this.#hand;
    if (hand === 0) hand = prev[0];
    while (visited[hand] !== 0 || hand === keep) {
      visited[hand] = 0;
      hand = prev[hand];
      if (hand === 0) hand = prev[0];
    }
    this.#hand = hand;
    return hand;
  }

  /**
   * Returns the value of an entry and marks it as visited. An evicted entry
   * whose value is still alive is added to the cache again.
   * @param {any} key
   * @returns {any} The value, or undefined when there is no such entry.
   */
  get(key) {
    const slot = this.#map.get(key);
    if (slot === undefined) return this.#revive(key);
    if (this.#expires !== undefined && this.#isExpired(slot)) {
      this.#expire(slot);
      return undefined;
    }
    this.#visited[slot] = 1;
    return this.#values[slot];
  }

  /**
   * Returns the value of an entry without marking it as visited.
   * @param {any} key
   * @returns {any} The value, or undefined when there is no such entry.
   */
  peek(key) {
    const slot = this.#map.get(key);
    if (slot === undefined) return this.#findEvicted(key)?.ref.deref();
    if (this.#expires !== undefined && this.#isExpired(slot)) {
      this.#expire(slot);
      return undefined;
    }
    return this.#values[slot];
  }

  /**
   * Returns whether the cache has an entry for a key, without marking it as
   * visited.
   * @param {any} key
   * @returns {boolean}
   */
  has(key) {
    const slot = this.#map.get(key);
    if (slot === undefined) return this.#findEvicted(key) !== undefined;
    if (this.#expires !== undefined && this.#isExpired(slot)) {
      this.#expire(slot);
      return false;
    }
    return true;
  }

  /**
   * Adds an entry as the newest, or replaces the value of an entry and marks
   * it as visited. When the cache is full, entries are evicted first. A value
   * that weighs more than maxWeight is not stored.
   * @param {any} key
   * @param {any} value
   * @param {{ ttl?: number }} [options]
   * @returns {SieveCache}
   */
  set(key, value, options) {
    if (this.#weigh !== undefined) {
      return this.#setWeighted(key, value, options);
    }
    const ttl = resolveTtl(options, this.#ttl, this.#generations);
    if (this.#advanceEvery !== 0) this.#countChange();
    if (key === 0) key = 0;  // Normalize -0, as Map does.
    const slot = this.#map.get(key);
    if (slot !== undefined &&
        (this.#expires === undefined || !this.#isExpired(slot))) {
      const old = this.#values[slot];
      this.#values[slot] = value;
      this.#setExpiry(slot, ttl);
      this.#visited[slot] = 1;
      if (this.#onEvict !== undefined && !sameValueZero(old, value)) {
        FunctionPrototypeCall(this.#onEvict, undefined, old, key, 'set');
      }
      return this;
    }
    return this.#setNew(slot, key, value, ttl);
  }

  // The part of set() for a key without an entry, or, when slot is not
  // undefined, with an expired one. It is separate because V8 does not inline
  // functions of more than 460 bytes of bytecode, which would make replacing the
  // value of an entry about 30% slower.
  #setNew(slot, key, value, ttl) {
    if (this.#evicted !== undefined) this.#evicted.delete(key);
    let evictedKey;
    let evictedValue;
    let reason;
    if (slot !== undefined) {
      evictedKey = key;
      evictedValue = this.#values[slot];
      reason = 'expire';
      this.#remove(slot);
    } else if (this.#size === this.#capacity) {
      const victim = this.#sieve(0);
      evictedKey = this.#keys[victim];
      evictedValue = this.#values[victim];
      reason = this.#removeEvicted(victim);
    }
    this.#add(key, value, ttl);
    if (reason !== undefined && this.#onEvict !== undefined) {
      FunctionPrototypeCall(this.#onEvict, undefined,
                            evictedValue, evictedKey, reason);
    }
    return this;
  }

  // Adds an entry at the head. There must be room for it.
  #add(key, value, ttl) {
    let slot = this.#free;
    if (slot !== 0) {
      this.#free = this.#next[slot];
    } else {
      slot = ++this.#used;
      if (slot === this.#next.length) this.#grow();
    }
    this.#keys[slot] = key;
    this.#values[slot] = value;
    this.#map.set(key, slot);
    const next = this.#next;
    const head = next[0];
    next[slot] = head;
    this.#prev[head] = slot;
    this.#prev[slot] = 0;
    next[0] = slot;
    this.#stamps[slot] = ++this.#clock;
    this.#setExpiry(slot, ttl);
    this.#size++;
    return slot;
  }

  // Evicts the entry that the hand finds, other than the one at the slot keep.
  #evict(keep, removed) {
    const slot = this.#sieve(keep);
    const key = this.#keys[slot];
    const value = this.#values[slot];
    const reason = this.#removeEvicted(slot);
    removed?.add(value, key, reason);
  }

  // Removes the entry that is evicted, and keeps it to be revived when it can
  // be. Returns the reason to report.
  #removeEvicted(slot) {
    if (this.#isExpired(slot)) {
      this.#remove(slot);
      return 'expire';
    }
    if (this.#evicted !== undefined) {
      const value = this.#values[slot];
      if (isWeakTarget(value)) {
        const expires = this.#expires === undefined ? 0 : this.#expires[slot];
        const weight = this.#weights === undefined ? 0 : this.#weights[slot];
        this.#evicted.add(this.#keys[slot], value, expires, weight);
      }
    }
    this.#remove(slot);
    return 'evict';
  }

  // Returns the record of an evicted entry that can be revived. Its WeakRef
  // then keeps returning the value until the current job ends.
  #findEvicted(key) {
    const entry = this.#evicted?.get(key);
    if (entry === undefined) return undefined;
    if ((entry.expires !== 0 && entry.expires <= this.#now()) ||
        entry.ref.deref() === undefined) {
      this.#evicted.delete(key);
      return undefined;
    }
    return entry;
  }

  // Adds an evicted entry to the cache again, with the weight that was measured
  // and the expiry that was set when it was added first.
  #revive(key) {
    const entry = this.#findEvicted(key);
    if (entry === undefined) return undefined;
    if (key === 0) key = 0;  // Normalize -0, as Map does.
    const { ref, expires, weight } = entry;
    const value = ref.deref();
    this.#evicted.delete(key);
    const onEvict = this.#onEvict;
    const removed = onEvict === undefined ? undefined : new RemovedEntries();
    const weights = this.#weights;
    while (this.#size === this.#capacity ||
           (weights !== undefined && this.#weight > this.#maxWeight - weight)) {
      this.#evict(0, removed);
    }
    const slot = this.#add(key, value, Infinity);
    if (expires !== 0) this.#expires[slot] = expires;
    if (weights !== undefined) {
      // Adding the entry can have replaced the array.
      this.#weights[slot] = weight;
      this.#weight += weight;
    }
    removed?.report(onEvict);
    return value;
  }

  // set() for a cache with a maxWeight, where one call can remove several
  // entries.
  #setWeighted(key, value, options) {
    const ttl = resolveTtl(options, this.#ttl, this.#generations);
    if (key === 0) key = 0;  // Normalize -0, as Map does.
    // The getters of options and weigh() can use the cache, so they are called
    // before it is read. From here on, nothing calls into user code until the
    // cache has been fully updated.
    const weight = measureWeight(this.#weigh, value, key);
    if (this.#advanceEvery !== 0) this.#countChange();
    if (this.#evicted !== undefined) this.#evicted.delete(key);
    const fits = weight <= this.#maxWeight;
    // The total weight that the other entries can have. Comparing with this,
    // rather than adding weight to the total, can't exceed the safe integers.
    const room = this.#maxWeight - weight;
    const onEvict = this.#onEvict;
    const removed = onEvict === undefined ? undefined : new RemovedEntries();
    let slot = this.#map.get(key);
    if (slot !== undefined) {
      const old = this.#values[slot];
      const expired = this.#isExpired(slot);
      if (expired) {
        removed?.add(old, key, 'expire');
      } else if (!sameValueZero(old, value)) {
        removed?.add(old, key, 'set');
      }
      if (expired || !fits) {
        this.#remove(slot);
        slot = undefined;
      }
    }
    if (!fits) {
      // Evicting the other entries would not make enough room.
      removed?.add(value, key, 'evict');
    } else if (slot === undefined) {
      while (this.#size === this.#capacity || this.#weight > room) {
        this.#evict(0, removed);
      }
      slot = this.#add(key, value, ttl);
      this.#weights[slot] = weight;
      this.#weight += weight;
    } else {
      this.#values[slot] = value;
      this.#setExpiry(slot, ttl);
      this.#weight -= this.#weights[slot];
      this.#weights[slot] = 0;
      while (this.#weight > room) this.#evict(slot, removed);
      this.#visited[slot] = 1;
      this.#weights[slot] = weight;
      this.#weight += weight;
    }
    removed?.report(onEvict);
    return this;
  }

  /**
   * Removes an entry.
   * @param {any} key
   * @returns {boolean} Whether an entry that had not expired was removed.
   */
  delete(key) {
    const slot = this.#map.get(key);
    if (slot === undefined) {
      const found = this.#findEvicted(key) !== undefined;
      if (found) this.#evicted.delete(key);
      return found;
    }
    if (this.#expires !== undefined && this.#isExpired(slot)) {
      this.#expire(slot);
      return false;
    }
    const value = this.#values[slot];
    key = this.#keys[slot];
    this.#remove(slot);
    if (this.#advanceEvery !== 0) this.#countChange();
    if (this.#onEvict !== undefined) {
      FunctionPrototypeCall(this.#onEvict, undefined, value, key, 'delete');
    }
    return true;
  }

  /** Removes all entries. */
  clear() {
    this.#evicted?.clear();
    if (this.#size === 0) return;
    const onEvict = this.#onEvict;
    let keys;
    let values;
    if (onEvict !== undefined) {
      keys = [];
      values = [];
      const prev = this.#prev;
      for (let slot = prev[0]; slot !== 0; slot = prev[slot]) {
        ArrayPrototypePush(keys, this.#keys[slot]);
        ArrayPrototypePush(values, this.#values[slot]);
      }
    }
    this.#reset();
    if (this.#advanceEvery !== 0) this.#countChange();
    if (onEvict !== undefined) callOnEvict(onEvict, keys, values, 'clear');
  }

  #reset() {
    const used = this.#used;
    const keys = this.#keys;
    const values = this.#values;
    for (let slot = 1; slot <= used; slot++) {
      keys[slot] = undefined;
      values[slot] = undefined;
    }
    // Slots after used are still clear.
    TypedArrayPrototypeFill(this.#stamps, 0, 0, used + 1);
    TypedArrayPrototypeFill(this.#visited, 0, 0, used + 1);
    if (this.#expires !== undefined) {
      TypedArrayPrototypeFill(this.#expires, 0, 0, used + 1);
    }
    if (this.#weights !== undefined) {
      TypedArrayPrototypeFill(this.#weights, 0, 0, used + 1);
      this.#weight = 0;
    }
    this.#map.clear();
    this.#next[0] = 0;
    this.#prev[0] = 0;
    this.#free = 0;
    this.#used = 0;
    this.#size = 0;
    this.#hand = 0;
  }

  /**
   * Removes all expired entries.
   * @returns {number} The number of entries removed.
   */
  prune() {
    this.#evicted?.prune(this.#now());
    const expires = this.#expires;
    if (expires === undefined || this.#size === 0) return 0;
    const time = this.#now();
    const prev = this.#prev;
    const onEvict = this.#onEvict;
    const keys = [];
    const values = [];
    let count = 0;
    for (let slot = prev[0]; slot !== 0;) {
      const before = prev[slot];
      const expiry = expires[slot];
      if (expiry !== 0 && expiry <= time) {
        if (onEvict !== undefined) {
          ArrayPrototypePush(keys, this.#keys[slot]);
          ArrayPrototypePush(values, this.#values[slot]);
        }
        this.#remove(slot);
        count++;
      }
      slot = before;
    }
    if (onEvict !== undefined) callOnEvict(onEvict, keys, values, 'expire');
    return count;
  }

  /**
   * Calls callback(value, key, cache) for each entry, from the oldest to the
   * newest. Does not mark the entries as visited.
   * @param {Function} callback
   * @param {any} [thisArg]
   */
  forEach(callback, thisArg) {
    validateFunction(callback, 'callback');
    const iterator = new CacheIterator(this, sieveCacheState, kEntries);
    let slot;
    while ((slot = iteratorAdvance(iterator)) !== 0) {
      FunctionPrototypeCall(callback, thisArg,
                            this.#values[slot], this.#keys[slot], this);
    }
  }

  /** @returns {Iterator<any>} The keys, from oldest to newest. */
  keys() {
    return new CacheIterator(this, sieveCacheState, kKeys);
  }

  /** @returns {Iterator<any>} The values, from oldest to newest. */
  values() {
    return new CacheIterator(this, sieveCacheState, kValues);
  }

  /** @returns {Iterator<[any, any]>} [key, value] pairs, oldest to newest. */
  entries() {
    return new CacheIterator(this, sieveCacheState, kEntries);
  }

  [customInspectSymbol](depth, options, inspect) {
    return inspectCache('SieveCache', this.#size, this, sieveCacheState,
                        depth, options, inspect);
  }

  static {
    // Not __proto__: null, which would put the object in dictionary mode,
    // where V8 cannot inline the accessors.
    sieveCacheState = {
      sign: 1,
      step: (cache) => cache.#prev,
      back: (cache) => cache.#next,
      stamps: (cache) => cache.#stamps,
      key: (cache, slot) => cache.#keys[slot],
      value: (cache, slot) => cache.#values[slot],
      expired: (cache, slot) => cache.#isExpired(slot),
    };
  }
}

defineMethodAlias(SieveCache, SymbolIterator, 'entries');
setToStringTag(SieveCache, 'SieveCache');

module.exports = {
  LRUCache,
  SieveCache,
};
