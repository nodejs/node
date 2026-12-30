'use strict';

const {
  MathMin,
  SafeWeakSet,
  SymbolDispose,
} = require('./internal/primordials');

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_STATE,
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
} = require('./internal/util');
const {
  setToStringTag,
} = require('./internal/collections');

// Calls ObjectPool's private release method, which cannot be replaced
// through the prototype. Set in ObjectPool's static block.
let releaseTo;

/**
 * An object acquired with ObjectPool.prototype.acquireDisposable(). Disposing
 * of it releases the object to the pool.
 */
class PooledObject {
  #pool;
  #value;

  constructor(pool, value) {
    this.#pool = pool;
    this.#value = value;
  }

  /**
   * The acquired object, or undefined once it has been released.
   * @type {any}
   */
  get value() {
    return this.#value;
  }

  /** Releases the object to the pool. Later calls do nothing. */
  [SymbolDispose]() {
    const pool = this.#pool;
    if (pool === undefined) return;
    const value = this.#value;
    this.#pool = undefined;
    this.#value = undefined;
    releaseTo(pool, value);
  }
}

setToStringTag(PooledObject, 'PooledObject');

/**
 * A pool of reusable objects. acquire() takes an idle object from the pool,
 * or creates one when the pool is empty, and release() returns an object to
 * the pool. The most recently released object is acquired first.
 */
class ObjectPool {
  #create;
  #reset;
  #max = 0;
  // The idle objects, oldest first, in #items[0..#size).
  #items = [];
  #size = 0;
  // With checks: 'release', the set of idle objects.
  #idle;

  /**
   * @param {{
   *   create: () => any,
   *   reset?: (object: any) => void,
   *   max?: number,
   *   checks?: 'none' | 'release',
   * }} options
   */
  constructor(options) {
    validateObject(options, 'options');
    const { create, reset, max = Infinity, checks = 'none' } = options;
    validateFunction(create, 'options.create');
    if (reset !== undefined) validateFunction(reset, 'options.reset');
    if (max !== Infinity) validateInteger(max, 'options.max', 0);
    validateOneOf(checks, 'options.checks', ['none', 'release']);
    this.#create = create;
    this.#reset = reset;
    this.#max = max;
    if (checks === 'release') this.#idle = new SafeWeakSet();
  }

  /**
   * The number of idle objects in the pool.
   * @type {number}
   */
  get size() {
    return this.#size;
  }

  /**
   * The maximum number of idle objects the pool keeps.
   * @type {number}
   */
  get max() {
    return this.#max;
  }

  /**
   * Takes the most recently released object from the pool, or creates an
   * object when the pool is empty.
   * @returns {any}
   */
  acquire() {
    const size = this.#size;
    if (size === 0) {
      const create = this.#create;
      return create();
    }
    const items = this.#items;
    const object = items[size - 1];
    items[size - 1] = undefined;
    this.#size = size - 1;
    if (this.#idle !== undefined) this.#idle.delete(object);
    return object;
  }

  /**
   * Acquires an object, wrapped in a PooledObject that releases it when it is
   * disposed of, as by a `using` declaration.
   * @returns {PooledObject}
   */
  acquireDisposable() {
    return new PooledObject(this, this.acquire());
  }

  /**
   * Returns an object to the pool. When the pool holds fewer than max idle
   * objects, reset(object) is called and the object is kept; otherwise the
   * object is dropped and reset is not called.
   * @param {any} object
   * @returns {boolean} Whether the object was kept.
   */
  release(object) {
    return this.#release(object);
  }

  #release(object) {
    const idle = this.#idle;
    if (idle !== undefined) {
      if (object === null ||
          (typeof object !== 'object' && typeof object !== 'function')) {
        throw new ERR_INVALID_ARG_TYPE('object', ['Object', 'Function'],
                                       object);
      }
      if (idle.has(object)) {
        throw new ERR_INVALID_STATE('The object is already in the pool');
      }
    }
    if (this.#size >= this.#max) return false;
    const reset = this.#reset;
    if (reset !== undefined) {
      reset(object);
      // reset() can use the pool, for example to release objects that the
      // object holds, so the pool can be full now, or hold the object.
      if (this.#size >= this.#max) return false;
      if (idle !== undefined && idle.has(object)) {
        throw new ERR_INVALID_STATE('The object is already in the pool');
      }
    }
    const size = this.#size;
    this.#items[size] = object;
    this.#size = size + 1;
    if (idle !== undefined) idle.add(object);
    return true;
  }

  /**
   * Drops up to count idle objects, the ones released longest ago first.
   * @param {number} [count] Defaults to the number of idle objects.
   * @returns {number} The number of objects dropped.
   */
  trim(count) {
    const size = this.#size;
    if (count === undefined) {
      count = size;
    } else {
      validateInteger(count, 'count', 0);
      count = MathMin(count, size);
    }
    const items = this.#items;
    const idle = this.#idle;
    if (idle !== undefined) {
      for (let i = 0; i < count; i++) idle.delete(items[i]);
    }
    const kept = size - count;
    for (let i = 0; i < kept; i++) items[i] = items[i + count];
    for (let i = kept; i < size; i++) items[i] = undefined;
    this.#size = kept;
    return count;
  }

  /** Drops all idle objects. */
  clear() {
    this.trim();
  }

  [customInspectSymbol](depth, options, inspect) {
    if (depth < 0) return options.stylize('[ObjectPool]', 'special');
    return `ObjectPool ${inspect({ size: this.#size, max: this.#max }, options)}`;
  }

  static {
    releaseTo = (pool, object) => pool.#release(object);
  }
}

setToStringTag(ObjectPool, 'ObjectPool');

module.exports = {
  ObjectPool,
};
