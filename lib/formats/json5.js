'use strict';

const {
  ArrayIsArray,
  ArrayPrototypeIncludes,
  ArrayPrototypePop,
  ArrayPrototypePush,
  BooleanPrototypeValueOf,
  FunctionPrototypeCall,
  MathFloor,
  MathMin,
  Number,
  ObjectDefineProperty,
  ObjectKeys,
  RegExpPrototypeExec,
  SafeMap,
  SafeSet,
  String,
  StringPrototypeCharCodeAt,
  StringPrototypeRepeat,
  StringPrototypeReplaceAll,
  StringPrototypeSlice,
  TypeError,
} = primordials;

const {
  codes: {
    ERR_INVALID_ARG_VALUE,
  },
} = require('internal/errors');
const { emitExperimentalWarning } = require('internal/util');
const {
  isBigIntObject,
  isBooleanObject,
  isNumberObject,
  isStringObject,
} = require('internal/util/types');
const {
  parse: parseJson5,
  isIdentifierName,
} = internalBinding('json5');

emitExperimentalWarning('node:formats/json5');

function internalize(holder, name, reviver) {
  const value = holder[name];
  if (typeof value === 'object' && value !== null) {
    if (ArrayIsArray(value)) {
      for (let i = 0; i < value.length; i++) {
        reviveProperty(value, `${i}`, reviver);
      }
    } else {
      const keys = ObjectKeys(value);
      for (let i = 0; i < keys.length; i++) {
        reviveProperty(value, keys[i], reviver);
      }
    }
  }
  return FunctionPrototypeCall(reviver, holder, name, value);
}

function reviveProperty(holder, name, reviver) {
  const value = internalize(holder, name, reviver);
  if (value === undefined) {
    delete holder[name];
  } else {
    ObjectDefineProperty(holder, name, {
      __proto__: null,
      value,
      writable: true,
      enumerable: true,
      configurable: true,
    });
  }
}

/**
 * Parses JSON5 text.
 * @param {string} text
 * @param {Function} [reviver]
 * @returns {any}
 */
function parse(text, reviver) {
  // Convert like JSON.parse() does, including throwing for a Symbol.
  text = `${text}`;
  const value = parseJson5(text);
  if (typeof reviver === 'function') {
    return internalize({ '': value }, '', reviver);
  }
  return value;
}

// Strings that need no escape in either quote.
// eslint-disable-next-line no-control-regex
const kPlainString = /^[^'"\\\x00-\x1f\u2028\u2029]*$/;
const kAsciiIdentifier = /^[A-Za-z$_][\w$]*$/;
// eslint-disable-next-line no-control-regex
const kNonAscii = /[^\x00-\x7f]/;

const kEscapes = [
  '\\0', '\\x01', '\\x02', '\\x03', '\\x04', '\\x05', '\\x06', '\\x07',
  '\\b', '\\t', '\\n', '\\v', '\\f', '\\r', '\\x0e', '\\x0f',
  '\\x10', '\\x11', '\\x12', '\\x13', '\\x14', '\\x15', '\\x16', '\\x17',
  '\\x18', '\\x19', '\\x1a', '\\x1b', '\\x1c', '\\x1d', '\\x1e', '\\x1f',
];

function quoteString(value, quote) {
  if (RegExpPrototypeExec(kPlainString, value) !== null) {
    const q = quote ?? '\'';
    return q + value + q;
  }
  let singles = 0;
  let doubles = 0;
  let product = '';
  let start = 0;
  const length = value.length;
  for (let i = 0; i < length; i++) {
    const c = StringPrototypeCharCodeAt(value, i);
    let replacement;
    if (c === 0x27) {
      singles++;
      continue;
    } else if (c === 0x22) {
      doubles++;
      continue;
    } else if (c === 0x5C) {
      replacement = '\\\\';
    } else if (c < 0x20) {
      if (c === 0) {
        // \0 followed by a digit would read as an octal escape.
        const next = StringPrototypeCharCodeAt(value, i + 1);
        replacement = next >= 0x30 && next <= 0x39 ? '\\x00' : '\\0';
      } else {
        replacement = kEscapes[c];
      }
    } else if (c === 0x2028) {
      replacement = '\\u2028';
    } else if (c === 0x2029) {
      replacement = '\\u2029';
    } else {
      continue;
    }
    product += StringPrototypeSlice(value, start, i) + replacement;
    start = i + 1;
  }
  product += StringPrototypeSlice(value, start);
  const q = quote ?? (singles <= doubles ? '\'' : '"');
  if ((q === '\'' ? singles : doubles) > 0) {
    product = StringPrototypeReplaceAll(product, q, `\\${q}`);
  }
  return q + product + q;
}

// Whether each recent key can be unquoted, across calls: keys repeat within
// a document and between documents of the same shape. Long keys are not
// kept, so that the cache stays small.
const kIdentifierCacheSize = 4096;
const kMaxCachedKeyLength = 64;
let identifierCache = new SafeMap();

function isUnquotedKey(key) {
  let result = identifierCache.get(key);
  if (result !== undefined) return result;
  result = RegExpPrototypeExec(kAsciiIdentifier, key) !== null ||
    (RegExpPrototypeExec(kNonAscii, key) !== null && isIdentifierName(key));
  if (key.length <= kMaxCachedKeyLength) {
    if (identifierCache.size >= kIdentifierCacheSize) {
      identifierCache = new SafeMap();
    }
    identifierCache.set(key, result);
  }
  return result;
}

// A BigInt that toJSON5(), toJSON() and the replacer left as a BigInt, as
// JSON.stringify() reports it. JSON.stringify() itself cannot be used to
// throw: it would call BigInt.prototype.toJSON() again.
function throwBigInt() {
  // eslint-disable-next-line no-restricted-syntax
  throw new TypeError('Do not know how to serialize a BigInt');
}

class Stringifier {
  constructor(replacer, gap, quote) {
    this.replacerFunction = undefined;
    this.propertyList = undefined;
    this.gap = gap;
    this.quote = quote;
    this.stack = [];
    if (typeof replacer === 'function') {
      this.replacerFunction = replacer;
    } else if (ArrayIsArray(replacer)) {
      const list = new SafeSet();
      for (let i = 0; i < replacer.length; i++) {
        const item = replacer[i];
        if (typeof item === 'string') {
          list.add(item);
        } else if (typeof item === 'number' || isStringObject(item) ||
                   isNumberObject(item)) {
          list.add(String(item));
        }
      }
      this.propertyList = [...list];
    }
  }

  key(key) {
    return isUnquotedKey(key) ? key : quoteString(key, this.quote);
  }

  property(holder, key, value, indent) {
    if ((typeof value === 'object' && value !== null) ||
        typeof value === 'bigint') {
      const toJSON5 = value.toJSON5;
      if (typeof toJSON5 === 'function') {
        value = FunctionPrototypeCall(toJSON5, value, key);
      } else {
        const toJSON = value.toJSON;
        if (typeof toJSON === 'function') {
          value = FunctionPrototypeCall(toJSON, value, key);
        }
      }
    }
    if (this.replacerFunction !== undefined) {
      value = FunctionPrototypeCall(this.replacerFunction, holder, key, value);
    }

    switch (typeof value) {
      case 'string':
        return quoteString(value, this.quote);
      case 'number':
        return `${value}`;
      case 'boolean':
        return value ? 'true' : 'false';
      case 'bigint':
        return throwBigInt();
      case 'object':
        if (value === null) return 'null';
        if (isNumberObject(value)) return `${Number(value)}`;
        if (isStringObject(value)) return quoteString(String(value), this.quote);
        if (isBooleanObject(value)) {
          return BooleanPrototypeValueOf(value) ? 'true' : 'false';
        }
        if (isBigIntObject(value)) return throwBigInt();
        return ArrayIsArray(value) ?
          this.array(value, indent) :
          this.object(value, indent);
      default:
        return undefined;
    }
  }

  enter(value) {
    if (ArrayPrototypeIncludes(this.stack, value)) {
      // eslint-disable-next-line no-restricted-syntax
      throw new TypeError('Converting circular structure to JSON5');
    }
    ArrayPrototypePush(this.stack, value);
  }

  object(value, indent) {
    this.enter(value);
    const inner = indent + this.gap;
    const keys = this.propertyList ?? ObjectKeys(value);
    const colon = this.gap === '' ? ':' : ': ';
    const separator = this.gap === '' ? ',' : `,\n${inner}`;
    let members = '';
    let first = true;
    for (let i = 0; i < keys.length; i++) {
      const key = keys[i];
      const text = this.property(value, key, value[key], inner);
      if (text === undefined) continue;
      if (first) {
        first = false;
      } else {
        members += separator;
      }
      members += this.key(key) + colon + text;
    }
    ArrayPrototypePop(this.stack);
    if (first) return '{}';
    if (this.gap === '') return `{${members}}`;
    return `{\n${inner}${members},\n${indent}}`;
  }

  array(value, indent) {
    this.enter(value);
    const inner = indent + this.gap;
    const separator = this.gap === '' ? ',' : `,\n${inner}`;
    let members = '';
    const length = value.length;
    for (let i = 0; i < length; i++) {
      if (i > 0) members += separator;
      members += this.property(value, `${i}`, value[i], inner) ?? 'null';
    }
    ArrayPrototypePop(this.stack);
    if (length === 0) return '[]';
    if (this.gap === '') return `[${members}]`;
    return `[\n${inner}${members},\n${indent}]`;
  }
}

function getGap(space) {
  if (isNumberObject(space)) {
    space = Number(space);
  } else if (isStringObject(space)) {
    space = String(space);
  }
  if (typeof space === 'number') {
    const count = MathMin(10, MathFloor(space));
    return count >= 1 ? StringPrototypeRepeat(' ', count) : '';
  }
  if (typeof space === 'string') return StringPrototypeSlice(space, 0, 10);
  return '';
}

/**
 * Converts a value to JSON5 text.
 * @param {any} value
 * @param {Function|Array|object} [replacer] A replacer as for
 *   JSON.stringify(), or an object with `replacer`, `space` and `quote`.
 * @param {string|number} [space]
 * @returns {string|undefined}
 */
function stringify(value, replacer, space) {
  let quote;
  if (replacer !== null && typeof replacer === 'object' &&
      !ArrayIsArray(replacer)) {
    ({ replacer, space, quote } = replacer);
    if (quote !== undefined && quote !== '\'' && quote !== '"') {
      throw new ERR_INVALID_ARG_VALUE('options.quote', quote,
                                      'must be \' or "');
    }
  }
  const stringifier = new Stringifier(replacer, getGap(space), quote);
  return stringifier.property({ '': value }, '', value, '');
}

module.exports = {
  parse,
  stringify,
};
