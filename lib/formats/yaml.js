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
    ERR_NO_FORMAT_SUPPORT,
  },
} = require('internal/errors');
const { emitExperimentalWarning, kEmptyObject } = require('internal/util');
const { validateBoolean, validateObject } = require('internal/validators');
const {
  isAnyArrayBuffer,
  isArrayBufferView,
} = require('internal/util/types');
if (!internalBinding('config').hasYAML) {
  throw new ERR_NO_FORMAT_SUPPORT('YAML');
}

const { parse: parseYAML } = internalBinding('yaml');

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

module.exports = {
  parse,
};
