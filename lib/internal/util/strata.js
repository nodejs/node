'use strict';

const {
  ArrayPrototypeIndexOf,
  ArrayPrototypePush,
  ArrayPrototypeSplice,
  ObjectDefineProperty,
  ObjectGetOwnPropertyDescriptor,
  ObjectSetPrototypeOf,
  SafeMap,
  SafeWeakMap,
} = primordials;
const { kEmptyObject } = require('internal/util');

// Temporary replacements of object properties that can be undone in any order.
//
// Saving the old value of a property and putting it back later only works when
// the last replacement is undone first. In any other order, undoing one
// replacement discards a newer one, or brings back one that was already undone.
//
// Here, the replacements of a property are layers, oldest first. Each layer
// holds the property as it was when the layer was added. Removing the newest
// layer writes that back. Removing any other layer hands it to the layer above
// instead, as if the removed layer had never been there.

/**
 * @typedef {object} Layer
 * @property {PropertyDescriptor|undefined} saved The own property that this
 *   layer replaced, or undefined if there was none.
 * @property {'get'|'set'|undefined} accessor The half of an accessor property
 *   that this layer replaced, or undefined if it replaced the whole property.
 * @property {Function|undefined} fn The replacement for that half.
 */

/** @type {WeakMap<object, Map<string|symbol, Layer[]>>} */
const patchedObjects = new SafeWeakMap();

function getOwnDescriptor(object, key) {
  const descriptor = ObjectGetOwnPropertyDescriptor(object, key);
  return descriptor && ObjectSetPrototypeOf(descriptor, null);
}

function getLayers(object, key) {
  let properties = patchedObjects.get(object);
  if (properties === undefined) {
    properties = new SafeMap();
    patchedObjects.set(object, properties);
  }
  let layers = properties.get(key);
  if (layers === undefined) {
    layers = [];
    properties.set(key, layers);
  }
  return layers;
}

function removeLayer(object, key, layer) {
  const properties = patchedObjects.get(object);
  const layers = properties?.get(key);
  const index = layers === undefined ? -1 : ArrayPrototypeIndexOf(layers, layer);
  if (index === -1) {
    return;  // Already removed.
  }

  ArrayPrototypeSplice(layers, index, 1);
  if (layers.length === 0) {
    properties.delete(key);
    if (properties.size === 0) {
      patchedObjects.delete(object);
    }
  }

  let descriptor = layer.saved;
  for (let i = index; i < layers.length; i++) {
    const above = layers[i];
    above.saved = descriptor;
    if (above.accessor === undefined) {
      return;  // This layer hides everything below it.
    }
    // This layer replaced half of the property. The other half shows through
    // from below, and that is what has just changed.
    descriptor = {
      __proto__: null,
      configurable: descriptor?.configurable ?? true,
      enumerable: descriptor?.enumerable ?? true,
      get: descriptor?.get,
      set: descriptor?.set,
      [above.accessor]: above.fn,
    };
  }

  if (descriptor === undefined) {
    delete object[key];
  } else {
    ObjectDefineProperty(object, key, descriptor);
  }
}

/**
 * Replaces a property of an object until the returned function is called.
 * Properties that are replaced more than once can be restored in any order.
 * @param {object|Function} object
 * @param {string|symbol} key
 * @param {PropertyDescriptor} descriptor The complete replacement.
 * @param {'get'|'set'} [accessor] Set this if only the getter or only the
 *   setter in `descriptor` is a replacement, and the other one is unchanged.
 * @returns {() => void} Undoes this replacement. Does nothing when called again.
 */
function patchProperty(object, key, descriptor, accessor) {
  const saved = getOwnDescriptor(object, key);
  if (saved === undefined) {
    // Restoring removes the property, so it has to be configurable even if it
    // hides an inherited property that is not.
    descriptor = { __proto__: null, ...descriptor, configurable: true };
  }
  ObjectDefineProperty(object, key, descriptor);

  const layer = {
    __proto__: kEmptyObject,
    saved,
    accessor,
    fn: accessor === undefined ? undefined : descriptor[accessor],
  };
  ArrayPrototypePush(getLayers(object, key), layer);
  return () => removeLayer(object, key, layer);
}

module.exports = {
  patchProperty,
};
