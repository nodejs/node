'use strict';

const {
  JSONParse,
} = primordials;

const { emitExperimentalWarning } = require('internal/util');
const { parseJsonc, stripJsonComments } = internalBinding('util');

emitExperimentalWarning('node:formats/jsonc');

/**
 * Parses JSON text that may contain comments and trailing commas.
 * The comments and trailing commas are removed and the result is parsed as
 * by `JSON.parse()`.
 * @param {string} text
 * @param {Function} [reviver]
 * @returns {any}
 */
function parse(text, reviver) {
  // Convert like JSON.parse() does, including throwing for a Symbol.
  text = `${text}`;
  // v8::JSON::Parse() has no reviver, so JSON.parse() handles that case.
  if (typeof reviver === 'function') {
    return JSONParse(stripJsonComments(text), reviver);
  }
  return parseJsonc(text);
}

module.exports = {
  parse,
};
