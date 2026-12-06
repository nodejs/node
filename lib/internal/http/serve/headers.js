'use strict';

// The ServerHeaders protocol of the Fetch Server API.
// https://fetch-server.proposal.wintertc.org/#serverheaders

const {
  ArrayIsArray,
  ArrayPrototypeJoin,
  ArrayPrototypePush,
  ArrayPrototypeReduce,
  ArrayPrototypeSort,
  FunctionPrototypeCall,
  MathMax,
  ObjectDefineProperties,
  ObjectGetPrototypeOf,
  ObjectPrototypePropertyIsEnumerable,
  ObjectSetPrototypeOf,
  ReflectGet,
  ReflectOwnKeys,
  SafeMap,
  StringPrototypeCharCodeAt,
  StringPrototypeToLowerCase,
  Symbol,
  SymbolIterator,
  SymbolToStringTag,
} = primordials;

const {
  codes: {
    ERR_HTTP_HEADERS_SENT,
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
    ERR_INVALID_THIS,
  },
} = require('internal/errors');

// Header values are validated with the Fetch rules (no NUL, CR or LF), hence
// the lenient flag passed to validateHeaderValue().
const {
  validateHeaderName,
  validateHeaderValue,
} = require('internal/http/outgoing');

const {
  converters,
} = require('internal/webidl');

const {
  customInspectSymbol: kInspect,
  kEnumerableProperty,
  kEmptyObject,
} = require('internal/util');

const { inspect } = require('internal/util/inspect');
const { isLatin1 } = internalBinding('buffer');
const { asciiEqualIgnoreCase } = require('internal/http/incoming');
const {
  isObject,
  trimHTTPWhitespace,
} = require('internal/http/serve/util');

/**
 * Converts V to a Web IDL ByteString.
 * @param {any} V
 * @param {string} name
 * @returns {string}
 */
function toByteString(V, name) {
  const str = typeof V === 'string' ? V :
    converters.DOMString(V, { __proto__: kEmptyObject, prefix: name });
  // isLatin1() is O(1) for strings with a one-byte representation.
  if (!isLatin1(str)) {
    throw new ERR_INVALID_ARG_VALUE(name, str,
                                    'must only contain characters <= U+00FF');
  }
  return str;
}

/**
 * Converts V to a string for a header name or value. The result is not
 * checked to be a ByteString: validateHeaderName() and validateHeaderValue()
 * reject code points above U+00FF.
 * @param {any} V
 * @param {string} name
 * @returns {string}
 */
function toHeaderString(V, name) {
  return typeof V === 'string' ? V :
    converters.DOMString(V, { __proto__: kEmptyObject, prefix: name });
}

// The prohibited trailer names (Section 10.3).
const kProhibitedTrailerNames = [
  'content-length', 'transfer-encoding', 'trailer',
  'connection', 'keep-alive', 'proxy-connection', 'te', 'upgrade',
  'host',
  'authorization', 'proxy-authorization', 'www-authenticate',
  'proxy-authenticate', 'cookie', 'set-cookie',
  'cache-control', 'expect', 'max-forwards', 'pragma', 'range', 'if-match',
  'if-none-match', 'if-modified-since', 'if-unmodified-since', 'if-range',
  'age', 'expires', 'date', 'location', 'retry-after', 'vary',
  'content-encoding', 'content-type', 'content-range',
];
const kProhibitedTrailerMaxLength = ArrayPrototypeReduce(
  kProhibitedTrailerNames, (max, name) => MathMax(max, name.length), 0);

// The prohibited trailer names indexed by length and lowercased first
// character, so that most allowed names are rejected with a single lookup.
// The comparison is ASCII case-insensitive and does not allocate a
// lowercased copy. The array is filled by pushing so that it stays packed.
const kProhibitedTrailers = [];
for (let i = 0; i < (kProhibitedTrailerMaxLength + 1) * 128; i++) {
  ArrayPrototypePush(kProhibitedTrailers, null);
}
for (let i = 0; i < kProhibitedTrailerNames.length; i++) {
  const name = kProhibitedTrailerNames[i];
  const key = name.length * 128 + StringPrototypeCharCodeAt(name, 0);
  kProhibitedTrailers[key] ??= [];
  ArrayPrototypePush(kProhibitedTrailers[key], name);
}

function isProhibitedTrailerName(name) {
  const length = name.length;
  if (length === 0 || length > kProhibitedTrailerMaxLength) return false;
  let first = StringPrototypeCharCodeAt(name, 0);
  if (first >= 0x41 && first <= 0x5a) first += 0x20;
  if (first >= 128) return false;
  const candidates = kProhibitedTrailers[length * 128 + first];
  if (candidates === null) return false;
  for (let i = 0; i < candidates.length; i++) {
    if (asciiEqualIgnoreCase(name, candidates[i])) return true;
  }
  return false;
}

/**
 * Removes fields with a prohibited trailer name from a header list.
 * @param {Array<[string, string]>} list
 * @returns {Array<[string, string]>}
 */
function filterTrailers(list) {
  const result = [];
  for (let i = 0; i < list.length; i++) {
    if (!isProhibitedTrailerName(list[i][0])) {
      ArrayPrototypePush(result, list[i]);
    }
  }
  return result;
}

// =============================================================================
// Header list operations (Fetch Standard)
// =============================================================================
// A header list is an Array of [name, value] pairs.

// Names are compared with asciiEqualIgnoreCase() against a lowercased name,
// so that the names in the list are not each copied to lower case.

function listIndexOf(list, lowerName, from = 0) {
  for (let i = from; i < list.length; i++) {
    if (asciiEqualIgnoreCase(list[i][0], lowerName)) return i;
  }
  return -1;
}

function listContains(list, name) {
  return listIndexOf(list, StringPrototypeToLowerCase(name)) !== -1;
}

function listGet(list, name) {
  const lower = StringPrototypeToLowerCase(name);
  let result = null;
  for (let i = 0; i < list.length; i++) {
    if (asciiEqualIgnoreCase(list[i][0], lower)) {
      result = result === null ? list[i][1] : `${result}, ${list[i][1]}`;
    }
  }
  return result;
}

function listGetAll(list, name) {
  const lower = StringPrototypeToLowerCase(name);
  const values = [];
  for (let i = 0; i < list.length; i++) {
    if (asciiEqualIgnoreCase(list[i][0], lower)) {
      ArrayPrototypePush(values, list[i][1]);
    }
  }
  return values;
}

// Removes the fields named lowerName at or after index from, in one pass.
function listRemoveFrom(list, lowerName, from) {
  let kept = from;
  for (let i = from; i < list.length; i++) {
    if (!asciiEqualIgnoreCase(list[i][0], lowerName)) list[kept++] = list[i];
  }
  list.length = kept;
}

function listDelete(list, name) {
  const lower = StringPrototypeToLowerCase(name);
  const index = listIndexOf(list, lower);
  if (index !== -1) listRemoveFrom(list, lower, index);
}

function listSet(list, name, value) {
  const lower = StringPrototypeToLowerCase(name);
  const index = listIndexOf(list, lower);
  if (index === -1) {
    ArrayPrototypePush(list, [name, value]);
    return;
  }
  list[index] = [list[index][0], value];
  listRemoveFrom(list, lower, index + 1);
}

function sortAndCombine(list) {
  const names = [];
  const values = new SafeMap();
  for (let i = 0; i < list.length; i++) {
    const lower = StringPrototypeToLowerCase(list[i][0]);
    const existing = values.get(lower);
    if (existing === undefined) {
      ArrayPrototypePush(names, lower);
      values.set(lower, [list[i][1]]);
    } else {
      ArrayPrototypePush(existing, list[i][1]);
    }
  }
  ArrayPrototypeSort(names);
  const result = [];
  for (let i = 0; i < names.length; i++) {
    const name = names[i];
    const nameValues = values.get(name);
    if (name === 'set-cookie') {
      for (let j = 0; j < nameValues.length; j++) {
        ArrayPrototypePush(result, [name, nameValues[j]]);
      }
    } else {
      ArrayPrototypePush(result, [name, ArrayPrototypeJoin(nameValues, ', ')]);
    }
  }
  return result;
}

function copyList(list) {
  const copy = [];
  for (let i = 0; i < list.length; i++) {
    ArrayPrototypePush(copy, [list[i][0], list[i][1]]);
  }
  return copy;
}

/**
 * Converts a ServerHeadersInit to a header list (Section 10.1).
 * @param {any} object
 * @param {string} [argName]
 * @returns {Array<[string, string]>}
 */
function convertHeadersInit(object, argName = 'headers') {
  if (!isObject(object)) {
    throw new ERR_INVALID_ARG_TYPE(argName, ['Array', 'Object'], object);
  }
  const list = [];
  const iteratorMethod = object[SymbolIterator];
  if (iteratorMethod !== undefined && iteratorMethod !== null) {
    if (typeof iteratorMethod !== 'function') {
      throw new ERR_INVALID_ARG_TYPE(argName, ['Array', 'Object'], object);
    }
    for (const pair of { [SymbolIterator]: () => FunctionPrototypeCall(iteratorMethod, object) }) {
      if (!isObject(pair) ||
          typeof pair[SymbolIterator] !== 'function') {
        throw new ERR_INVALID_ARG_VALUE(argName, pair,
                                        'must contain name/value pairs');
      }
      const items = [];
      for (const item of pair) {
        ArrayPrototypePush(items, toHeaderString(item, argName));
      }
      if (items.length !== 2) {
        throw new ERR_INVALID_ARG_VALUE(argName, pair,
                                        'must contain name/value pairs');
      }
      const name = items[0];
      const value = trimHTTPWhitespace(items[1]);
      validateHeaderName(name);
      validateHeaderValue(name, value, true);
      ArrayPrototypePush(list, [name, value]);
    }
    return list;
  }
  const keys = ReflectOwnKeys(object);
  for (let i = 0; i < keys.length; i++) {
    const key = keys[i];
    // Like [[GetOwnProperty]] and a check of [[Enumerable]], without
    // allocating a property descriptor.
    if (!ObjectPrototypePropertyIsEnumerable(object, key)) continue;
    const name = toHeaderString(key, argName);
    const value = trimHTTPWhitespace(
      toHeaderString(ReflectGet(object, key), argName));
    validateHeaderName(name);
    validateHeaderValue(name, value, true);
    ArrayPrototypePush(list, [name, value]);
  }
  return list;
}

// =============================================================================
// ServerHeaders
// =============================================================================

const kConstruct = Symbol('kConstruct');

let getHeaderList;
let getSortedPairs;
let setHeadersImmutable;
let isServerHeaders;

class ServerHeaders {
  #list;
  #immutable;
  // The result of sortAndCombine(), which iteration, forEach() and inspection
  // use. It is cleared by append(), delete() and set(). Code that changes the
  // list through getHeaderList() must do so before the headers are exposed.
  #sorted = null;

  static {
    getHeaderList = (headers) => headers.#list;
    getSortedPairs = (headers) => {
      headers.#sorted ??= sortAndCombine(headers.#list);
      return headers.#sorted;
    };
    setHeadersImmutable = (headers) => { headers.#immutable = true; };
    isServerHeaders = (value) => {
      return value != null && typeof value === 'object' && #list in value;
    };
  }

  constructor(key, list, immutable) {
    if (key !== kConstruct) {
      throw new ERR_INVALID_THIS('ServerHeaders cannot be constructed');
    }
    this.#list = list;
    this.#immutable = immutable;
  }

  #checkMutable() {
    if (this.#immutable) {
      throw new ERR_HTTP_HEADERS_SENT('modify');
    }
  }

  #validate(name, value) {
    validateHeaderName(name);
    validateHeaderValue(name, value, true);
    this.#checkMutable();
  }

  append(name, value) {
    if (!isServerHeaders(this)) throw new ERR_INVALID_THIS('ServerHeaders');
    name = toHeaderString(name, 'name');
    value = trimHTTPWhitespace(toHeaderString(value, 'value'));
    this.#validate(name, value);
    ArrayPrototypePush(this.#list, [name, value]);
    this.#sorted = null;
  }

  delete(name) {
    if (!isServerHeaders(this)) throw new ERR_INVALID_THIS('ServerHeaders');
    name = toHeaderString(name, 'name');
    validateHeaderName(name);
    this.#checkMutable();
    listDelete(this.#list, name);
    this.#sorted = null;
  }

  get(name) {
    if (!isServerHeaders(this)) throw new ERR_INVALID_THIS('ServerHeaders');
    name = toHeaderString(name, 'name');
    validateHeaderName(name);
    return listGet(this.#list, name);
  }

  getSetCookie() {
    if (!isServerHeaders(this)) throw new ERR_INVALID_THIS('ServerHeaders');
    return listGetAll(this.#list, 'set-cookie');
  }

  has(name) {
    if (!isServerHeaders(this)) throw new ERR_INVALID_THIS('ServerHeaders');
    name = toHeaderString(name, 'name');
    validateHeaderName(name);
    return listContains(this.#list, name);
  }

  set(name, value) {
    if (!isServerHeaders(this)) throw new ERR_INVALID_THIS('ServerHeaders');
    name = toHeaderString(name, 'name');
    value = trimHTTPWhitespace(toHeaderString(value, 'value'));
    this.#validate(name, value);
    listSet(this.#list, name, value);
    this.#sorted = null;
  }

  entries() {
    if (!isServerHeaders(this)) throw new ERR_INVALID_THIS('ServerHeaders');
    return createHeadersIterator(this, 'key+value');
  }

  keys() {
    if (!isServerHeaders(this)) throw new ERR_INVALID_THIS('ServerHeaders');
    return createHeadersIterator(this, 'key');
  }

  values() {
    if (!isServerHeaders(this)) throw new ERR_INVALID_THIS('ServerHeaders');
    return createHeadersIterator(this, 'value');
  }

  forEach(callback, thisArg = undefined) {
    if (!isServerHeaders(this)) throw new ERR_INVALID_THIS('ServerHeaders');
    if (typeof callback !== 'function') {
      throw new ERR_INVALID_ARG_TYPE('callback', 'Function', callback);
    }
    let pairs = getSortedPairs(this);
    for (let i = 0; i < pairs.length; i++) {
      FunctionPrototypeCall(callback, thisArg, pairs[i][1], pairs[i][0], this);
      // The list may have been modified by the callback.
      pairs = getSortedPairs(this);
    }
  }

  [kInspect](depth, options) {
    if (depth < 0) return 'ServerHeaders {}';
    const obj = { __proto__: kEmptyObject };
    const pairs = getSortedPairs(this);
    for (let i = 0; i < pairs.length; i++) {
      const name = pairs[i][0];
      const prev = obj[name];
      if (prev === undefined) {
        obj[name] = pairs[i][1];
      } else if (ArrayIsArray(prev)) {
        ArrayPrototypePush(prev, pairs[i][1]);
      } else {
        obj[name] = [prev, pairs[i][1]];
      }
    }
    const opts = {
      __proto__: kEmptyObject,
      ...options,
      depth: options.depth == null ? null : options.depth - 1,
    };
    return `ServerHeaders ${inspect(obj, opts)}`;
  }
}

ObjectDefineProperties(ServerHeaders.prototype, {
  append: kEnumerableProperty,
  delete: kEnumerableProperty,
  get: kEnumerableProperty,
  getSetCookie: kEnumerableProperty,
  has: kEnumerableProperty,
  set: kEnumerableProperty,
  entries: kEnumerableProperty,
  keys: kEnumerableProperty,
  values: kEnumerableProperty,
  forEach: kEnumerableProperty,
  // eslint-disable-next-line node-core/avoid-prototype-pollution
  [SymbolIterator]: {
    __proto__: kEmptyObject,
    configurable: true,
    writable: true,
    value: ServerHeaders.prototype.entries,
  },
  // eslint-disable-next-line node-core/avoid-prototype-pollution
  [SymbolToStringTag]: {
    __proto__: kEmptyObject,
    configurable: true,
    value: 'ServerHeaders',
  },
});

// Pair iterator, as for a Web IDL `iterable<ByteString, ByteString>`.
const kIteratorPrototype =
  ObjectGetPrototypeOf(ObjectGetPrototypeOf([][SymbolIterator]()));

const kHeadersIteratorPrototype = {
  __proto__: kIteratorPrototype,
  next() {
    const state = this?.[kIteratorState];
    if (state === undefined) {
      throw new ERR_INVALID_THIS('ServerHeaders Iterator');
    }
    const pairs = getSortedPairs(state.target);
    if (state.index >= pairs.length) {
      return { value: undefined, done: true };
    }
    const pair = pairs[state.index++];
    let value;
    switch (state.kind) {
      case 'key': value = pair[0]; break;
      case 'value': value = pair[1]; break;
      default: value = [pair[0], pair[1]];
    }
    return { value, done: false };
  },
};
ObjectDefineProperties(kHeadersIteratorPrototype, {
  next: kEnumerableProperty,
  // eslint-disable-next-line node-core/avoid-prototype-pollution
  [SymbolToStringTag]: {
    __proto__: kEmptyObject,
    configurable: true,
    value: 'ServerHeaders Iterator',
  },
});

const kIteratorState = Symbol('kIteratorState');

function createHeadersIterator(target, kind) {
  const iterator = { [kIteratorState]: { target, kind, index: 0 } };
  ObjectSetPrototypeOf(iterator, kHeadersIteratorPrototype);
  return iterator;
}

/**
 * Creates a server headers object (Section 10.1).
 * @param {Array<[string, string]>} [list]
 * @param {'mutable'|'immutable'} [mutability]
 * @returns {ServerHeaders}
 */
function createServerHeaders(list = [], mutability = 'mutable') {
  return new ServerHeaders(kConstruct, list, mutability === 'immutable');
}

module.exports = {
  ServerHeaders,
  convertHeadersInit,
  copyList,
  createServerHeaders,
  filterTrailers,
  getHeaderList,
  isProhibitedTrailerName,
  isServerHeaders,
  listContains,
  listDelete,
  listGet,
  listGetAll,
  listSet,
  setHeadersImmutable,
  toByteString,
};
