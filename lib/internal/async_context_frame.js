'use strict';

const {
  ObjectSetPrototypeOf,
  SafeMap,
  Symbol,
} = primordials;

const {
  getContinuationPreservedEmbedderData,
  setContinuationPreservedEmbedderData,
} = internalBinding('async_context_frame');

const kEmpty = Symbol('kEmpty');

function copyEntry(value, key) {
  this.set(key, value);
}

function cloneMap(priorMap) {
  const map = new SafeMap();
  priorMap.forEach(copyEntry, map);
  return map;
}

// Store up to 3 active AsyncLocalStorage entries directly as in-object fields
// (k0/v0, k1/v1, k2/v2) so common 1-3 store workloads allocate only the frame
// object itself with zero Map/Array backing store and O(1) property loads.
// Additional stores spill into a SafeMap so >3 concurrent stores remain O(1).
class AsyncContextFrame {
  constructor(store, data, prior) {
    if (arguments.length < 3) {
      prior = AsyncContextFrame.current();
    }
    if (prior === undefined || prior.size === 0) {
      this.size = 1;
      this.k0 = store;
      this.v0 = data;
      this.k1 = kEmpty;
      this.v1 = undefined;
      this.k2 = kEmpty;
      this.v2 = undefined;
      this.map = null;
      return;
    }

    const priorMap = prior.map;
    const k0 = prior.k0;
    let size = prior.size;
    let v0 = prior.v0;
    let k1 = prior.k1;
    let v1 = prior.v1;
    let k2 = prior.k2;
    let v2 = prior.v2;
    let map = priorMap === null ? null : cloneMap(priorMap);

    if (k0 === store) {
      v0 = data;
    } else if (k1 === store) {
      v1 = data;
    } else if (k2 === store) {
      v2 = data;
    } else if (map === null && size === 1) {
      size = 2;
      k1 = store;
      v1 = data;
    } else if (map === null && size === 2) {
      size = 3;
      k2 = store;
      v2 = data;
    } else if (map === null) {
      map = new SafeMap();
      map.set(store, data);
      size = 4;
    } else {
      const prevMapSize = map.size;
      map.set(store, data);
      size += map.size - prevMapSize;
    }

    this.size = size;
    this.k0 = k0;
    this.v0 = v0;
    this.k1 = k1;
    this.v1 = v1;
    this.k2 = k2;
    this.v2 = v2;
    this.map = map;
  }

  static current() {
    return getContinuationPreservedEmbedderData();
  }

  static set(frame) {
    setContinuationPreservedEmbedderData(frame);
  }

  static exchange(frame) {
    const prior = this.current();
    this.set(frame);
    return prior;
  }

  static disable(store) {
    const frame = this.current();
    frame?.disable(store);
  }

  get(store, fallback) {
    if (this.k0 === store) {
      return this.v0;
    }
    if (this.k1 === store) {
      return this.v1;
    }
    if (this.k2 === store) {
      return this.v2;
    }
    const map = this.map;
    if (map !== null) {
      const value = map.get(store);
      if (value !== undefined || map.has(store)) {
        return value;
      }
    }
    return fallback;
  }

  disable(store) {
    if (this.k0 === store) {
      this.k0 = this.k1;
      this.v0 = this.v1;
      this.k1 = this.k2;
      this.v1 = this.v2;
      this.k2 = kEmpty;
      this.v2 = undefined;
      this.size--;
      return;
    }
    if (this.k1 === store) {
      this.k1 = this.k2;
      this.v1 = this.v2;
      this.k2 = kEmpty;
      this.v2 = undefined;
      this.size--;
      return;
    }
    if (this.k2 === store) {
      this.k2 = kEmpty;
      this.v2 = undefined;
      this.size--;
      return;
    }
    const map = this.map;
    if (map !== null && map.delete(store)) {
      this.size--;
      if (map.size === 0) {
        this.map = null;
      }
    }
  }
}

ObjectSetPrototypeOf(AsyncContextFrame.prototype, null);

module.exports = AsyncContextFrame;
