'use strict';

const {
  ObjectIs,
  ReflectApply,
  Symbol,
} = primordials;

const {
  validateObject,
} = require('internal/validators');

const AsyncContextFrame = require('internal/async_context_frame');
const { AsyncResource } = require('async_hooks');

const RunScope = require('internal/async_local_storage/run_scope');
const { kEmptyObject } = require('internal/util');

const kNotFound = Symbol('kNotFound');

class AsyncLocalStorage {
  #defaultValue = undefined;
  #name = undefined;

  /**
   * @typedef {object} AsyncLocalStorageOptions
   * @property {any} [defaultValue] - The default value to use when no value is set.
   * @property {string} [name] - The name of the storage.
   */
  /**
   * @param {AsyncLocalStorageOptions} [options]
   */
  constructor(options = kEmptyObject) {
    validateObject(options, 'options');
    this.#defaultValue = options.defaultValue;

    if (options.name !== undefined) {
      this.#name = `${options.name}`;
    }
  }

  /** @type {string} */
  get name() { return this.#name || ''; }

  static bind(fn) {
    return AsyncResource.bind(fn);
  }

  static snapshot() {
    return AsyncLocalStorage.bind((cb, ...args) => cb(...args));
  }

  disable() {
    AsyncContextFrame.disable(this);
  }

  enterWith(data) {
    const frame = new AsyncContextFrame(this, data, AsyncContextFrame.current());
    AsyncContextFrame.set(frame);
  }

  run(data, fn, ...args) {
    const priorFrame = AsyncContextFrame.current();
    const priorRaw = priorFrame === undefined ? kNotFound : priorFrame.get(this, kNotFound);
    const prior = priorRaw === kNotFound ? this.#defaultValue : priorRaw;
    if (ObjectIs(prior, data)) {
      return ReflectApply(fn, null, args);
    }
    const frame = new AsyncContextFrame(this, data, priorFrame);
    const size = frame.size;
    AsyncContextFrame.set(frame);
    try {
      return ReflectApply(fn, null, args);
    } finally {
      // Frames are only ever deleted from, so the same frame with the same
      // size is untouched. Otherwise keep what fn() changed.
      if (AsyncContextFrame.current() === frame && frame.size === size) {
        AsyncContextFrame.set(priorFrame);
      } else if (priorRaw === kNotFound) {
        AsyncContextFrame.disable(this);
      } else {
        this.enterWith(priorRaw);
      }
    }
  }

  exit(fn, ...args) {
    return this.run(undefined, fn, ...args);
  }

  getStore() {
    const frame = AsyncContextFrame.current();
    if (frame === undefined) {
      return this.#defaultValue;
    }
    if (frame.k0 === this) {
      return frame.v0;
    }
    if (frame.k1 === this) {
      return frame.v1;
    }
    if (frame.k2 === this) {
      return frame.v2;
    }
    const map = frame.map;
    if (map !== null) {
      const value = map.get(this);
      if (value !== undefined || map.has(this)) {
        return value;
      }
    }
    return this.#defaultValue;
  }

  withScope(store) {
    return new RunScope(this, store);
  }
}

module.exports = AsyncLocalStorage;
