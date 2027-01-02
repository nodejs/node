'use strict';

const {
  ArrayIsArray,
  ArrayPrototypeIncludes,
  ArrayPrototypePush,
  BigIntPrototypeValueOf,
  BooleanPrototypeValueOf,
  FunctionPrototypeCall,
  JSONIsRawJSON,
  MathMax,
  MathMin,
  MathTrunc,
  NumberIsNaN,
  NumberMAX_SAFE_INTEGER,
  NumberPrototypeToString,
  ObjectKeys,
  SafeMap,
  String,
  StringPrototypeCharCodeAt,
  StringPrototypeIsWellFormed,
  Symbol,
} = primordials;

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
    ERR_INVALID_YAML,
    ERR_NO_FORMAT_SUPPORT,
  },
} = require('internal/errors');
const { emitExperimentalWarning, kEmptyObject } = require('internal/util');
const { validateBoolean, validateObject } = require('internal/validators');
const {
  isAnyArrayBuffer,
  isArrayBufferView,
  isBigIntObject,
  isBooleanObject,
  isNumberObject,
  isStringObject,
} = require('internal/util/types');
if (!internalBinding('config').hasYAML) {
  throw new ERR_NO_FORMAT_SUPPORT('YAML');
}

const {
  parse: parseYAML,
  stringify: stringifyYAML,
} = internalBinding('yaml');

emitExperimentalWarning('YAML');

// A string is passed to the parser as UTF-8, where a lone surrogate would
// silently become U+FFFD. Binary input is validated by the parser.
function throwLoneSurrogate(text) {
  let line = 1;
  let column = 1;
  // A leading byte order mark is not part of the first line.
  for (let i = StringPrototypeCharCodeAt(text, 0) === 0xFEFF ? 1 : 0; i < text.length; i++) {
    const c = StringPrototypeCharCodeAt(text, i);
    if (c >= 0xD800 && c <= 0xDBFF) {
      const next = StringPrototypeCharCodeAt(text, i + 1);
      if (next >= 0xDC00 && next <= 0xDFFF) {
        i++;
        column++;
        continue;
      }
    }
    if (c >= 0xD800 && c <= 0xDFFF) {
      throw new ERR_INVALID_YAML(
        `Character U+${NumberPrototypeToString(c, 16)} is not allowed in YAML ` +
        `(line ${line}, column ${column})`);
    }
    if (c === 0x0A || (c === 0x0D && StringPrototypeCharCodeAt(text, i + 1) !== 0x0A)) {
      line++;
      column = 1;
    } else {
      column++;
    }
  }
}

/**
 * Parses YAML text that holds at most one document, and returns its value.
 * @param {string | ArrayBuffer | SharedArrayBuffer | ArrayBufferView} input
 * @param {{ throwIfInvalid?: boolean }} [options]
 * @returns {unknown}
 */
function parse(input, options = kEmptyObject) {
  if (typeof input !== 'string' && !isArrayBufferView(input) && !isAnyArrayBuffer(input)) {
    throw new ERR_INVALID_ARG_TYPE(
      'input', ['string', 'ArrayBuffer', 'SharedArrayBuffer', 'ArrayBufferView'], input);
  }
  validateObject(options, 'options');
  const { throwIfInvalid = true } = options;
  validateBoolean(throwIfInvalid, 'options.throwIfInvalid');
  if (typeof input === 'string' && !StringPrototypeIsWellFormed(input)) {
    if (throwIfInvalid) throwLoneSurrogate(input);
    return undefined;
  }
  return parseYAML(input, throwIfInvalid);
}

// The limits of the parser and of the emitter.
const kMaxDepth = 1000;
const kMaxIndent = 9;
const kDefaultIndent = 2;

// stringify() visits the value and records what it finds as a flat list of
// events, which the binding turns into text. Strings, booleans and null are
// their own event; the other events are one of these codes, followed by an
// operand for kNumber (the number) and kAlias (the index of the kSequence or
// kMapping event of the collection).
const kNumber = 0;
const kSequence = 1;
const kMapping = 2;
const kAnchoredSequence = 3;
const kAnchoredMapping = 4;
const kEndSequence = 5;
const kEndMapping = 6;
const kAlias = 7;

const kSkip = Symbol('kSkip');

class Serializer {
  constructor(replacer, allowList) {
    this.replacer = replacer;
    this.allowList = allowList;
    this.events = [];
    // The collections written so far, with the index of their first event.
    this.refs = new SafeMap();
    this.depth = 0;
  }
}

// Applies toJSON() and the replacer and unwraps boxed primitives, as
// JSON.stringify() does. Returns kSkip for values that have no representation.
function prepare(s, holder, key, value) {
  if ((typeof value === 'object' && value !== null) ||
      typeof value === 'function' || typeof value === 'bigint') {
    const toJSON = value.toJSON;
    if (typeof toJSON === 'function') {
      value = FunctionPrototypeCall(toJSON, value, key);
    }
  }
  if (s.replacer !== undefined) {
    value = FunctionPrototypeCall(s.replacer, holder, key, value);
  }
  if (typeof value === 'object' && value !== null) {
    if (JSONIsRawJSON(value)) {
      throw new ERR_INVALID_ARG_VALUE('value', value, 'cannot be a JSON.rawJSON() object');
    }
    if (isNumberObject(value)) {
      value = +value;
    } else if (isStringObject(value)) {
      value = String(value);
    } else if (isBooleanObject(value)) {
      value = BooleanPrototypeValueOf(value);
    } else if (isBigIntObject(value)) {
      value = BigIntPrototypeValueOf(value);
    }
  }
  switch (typeof value) {
    case 'undefined':
    case 'function':
    case 'symbol':
      return kSkip;
    case 'bigint':
      throw new ERR_INVALID_ARG_VALUE('value', value, 'cannot be a BigInt');
    case 'string':
      checkString(value);
      return value;
    default:
      return value;
  }
}

// YAML text is Unicode: a lone surrogate has no representation.
function checkString(string) {
  if (!StringPrototypeIsWellFormed(string)) {
    throw new ERR_INVALID_ARG_VALUE('value', string, 'cannot hold a lone surrogate');
  }
}

// The length of an array as JSON.stringify() reads it: a proxy can report
// any value.
function toLength(length) {
  return MathMin(MathMax(MathTrunc(+length) || 0, 0), NumberMAX_SAFE_INTEGER);
}

// Records a prepared value.
function write(s, value) {
  const { events } = s;
  if (typeof value === 'number') {
    ArrayPrototypePush(events, kNumber, value);
    return;
  }
  if (typeof value !== 'object' || value === null) {
    ArrayPrototypePush(events, value);
    return;
  }
  // A collection reached again is an alias of its first occurrence, which
  // gets an anchor. This is also how cycles are written.
  const seen = s.refs.get(value);
  if (seen !== undefined) {
    if (events[seen] === kSequence) {
      events[seen] = kAnchoredSequence;
    } else if (events[seen] === kMapping) {
      events[seen] = kAnchoredMapping;
    }
    ArrayPrototypePush(events, kAlias, seen);
    return;
  }
  if (++s.depth > kMaxDepth) {
    throw new ERR_INVALID_ARG_VALUE(
      'value', value, `cannot be nested deeper than ${kMaxDepth} levels`);
  }
  s.refs.set(value, events.length);
  if (ArrayIsArray(value)) {
    ArrayPrototypePush(events, kSequence);
    const length = toLength(value.length);
    for (let i = 0; i < length; i++) {
      const item = prepare(s, value, String(i), value[i]);
      write(s, item === kSkip ? null : item);
    }
    ArrayPrototypePush(events, kEndSequence);
  } else {
    ArrayPrototypePush(events, kMapping);
    const keys = s.allowList === undefined ? ObjectKeys(value) : s.allowList;
    for (let i = 0; i < keys.length; i++) {
      const key = keys[i];
      const item = prepare(s, value, key, value[key]);
      if (item === kSkip) continue;
      checkString(key);
      ArrayPrototypePush(events, key);
      write(s, item);
    }
    ArrayPrototypePush(events, kEndMapping);
  }
  s.depth--;
}

// Returns the number of spaces of an indentation level, or 0 for flow style.
function normalizeSpace(space) {
  if (space === undefined) return kDefaultIndent;
  if (typeof space === 'number') {
    if (NumberIsNaN(space) || space < 1) return 0;
    return MathMin(kMaxIndent, space) | 0;
  }
  if (typeof space !== 'string') {
    throw new ERR_INVALID_ARG_TYPE('options.space', ['number', 'string'], space);
  }
  const indent = MathMin(kMaxIndent, space.length);
  for (let i = 0; i < indent; i++) {
    if (StringPrototypeCharCodeAt(space, i) !== 0x20) {
      throw new ERR_INVALID_ARG_VALUE(
        'options.space', space, 'must contain only spaces');
    }
  }
  return indent;
}

// Returns the replacer function, or the list of allowed keys, as
// JSON.stringify() interprets the argument.
function normalizeReplacer(replacer) {
  if (replacer === undefined) return { __proto__: null };
  if (typeof replacer === 'function') {
    return { __proto__: null, replacer };
  }
  if (ArrayIsArray(replacer)) {
    const allowList = [];
    const length = toLength(replacer.length);
    for (let i = 0; i < length; i++) {
      let key = replacer[i];
      if (typeof key !== 'string' && typeof key !== 'number' &&
          !isNumberObject(key) && !isStringObject(key)) {
        continue;
      }
      key = String(key);
      if (!ArrayPrototypeIncludes(allowList, key)) {
        ArrayPrototypePush(allowList, key);
      }
    }
    return { __proto__: null, allowList };
  }
  throw new ERR_INVALID_ARG_TYPE(
    'options.replacer', ['Function', 'Array'], replacer);
}

/**
 * Serializes a value as a YAML document, visiting it as JSON.stringify()
 * does. The document is in block style, or in flow style on one line when
 * `space` is 0.
 * @param {any} value
 * @param {{ replacer?: Function | Array, space?: number | string }} [options]
 * @returns {string | undefined}
 */
function stringify(value, options = kEmptyObject) {
  validateObject(options, 'options');
  const { replacer, space } = options;
  const indent = normalizeSpace(space);
  const { replacer: replacerFn, allowList } = normalizeReplacer(replacer);
  const s = new Serializer(replacerFn, allowList);
  const root = prepare(s, { '': value }, '', value);
  if (root === kSkip) return undefined;
  write(s, root);
  return stringifyYAML(s.events, indent);
}

module.exports = {
  parse,
  stringify,
};
