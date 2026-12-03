'use strict';

const {
  NumberPrototypeToString,
  StringPrototypeCharCodeAt,
  StringPrototypeIsWellFormed,
} = primordials;

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_YAML,
  },
} = require('internal/errors');
const { emitExperimentalWarning, kEmptyObject } = require('internal/util');
const { validateBoolean, validateObject } = require('internal/validators');
const {
  isAnyArrayBuffer,
  isArrayBufferView,
} = require('internal/util/types');
const { parse: parseYAML } = internalBinding('yaml');

emitExperimentalWarning('YAML');

let textDecoder;
function decode(input) {
  textDecoder ??= new (require('internal/encoding').TextDecoder)('utf-8');
  return textDecoder.decode(input);
}

// The parser reads UTF-8, where a lone surrogate would silently become
// U+FFFD.
function throwLoneSurrogate(text) {
  let line = 1;
  let column = 1;
  for (let i = 0; i < text.length; i++) {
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
 * Parses YAML text. Text with one document yields its value, text with
 * several documents yields an array of their values.
 * @param {string | ArrayBuffer | SharedArrayBuffer | ArrayBufferView} input
 * @param {{ throwIfInvalid?: boolean }} [options]
 * @returns {unknown}
 */
function parse(input, options = kEmptyObject) {
  let text;
  if (typeof input === 'string') {
    text = input;
  } else if (isArrayBufferView(input) || isAnyArrayBuffer(input)) {
    text = decode(input);
  } else {
    throw new ERR_INVALID_ARG_TYPE(
      'input', ['string', 'ArrayBuffer', 'SharedArrayBuffer', 'ArrayBufferView'], input);
  }
  validateObject(options, 'options');
  const { throwIfInvalid = true } = options;
  validateBoolean(throwIfInvalid, 'options.throwIfInvalid');
  if (!StringPrototypeIsWellFormed(text)) {
    if (throwIfInvalid) throwLoneSurrogate(text);
    return undefined;
  }
  return parseYAML(text, throwIfInvalid);
}

module.exports = {
  parse,
};
