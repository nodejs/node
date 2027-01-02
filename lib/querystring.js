// Copyright Joyent, Inc. and other Node contributors.
//
// Permission is hereby granted, free of charge, to any person obtaining a
// copy of this software and associated documentation files (the
// "Software"), to deal in the Software without restriction, including
// without limitation the rights to use, copy, modify, merge, publish,
// distribute, sublicense, and/or sell copies of the Software, and to permit
// persons to whom the Software is furnished to do so, subject to the
// following conditions:
//
// The above copyright notice and this permission notice shall be included
// in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
// OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
// MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN
// NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
// DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
// OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
// USE OR OTHER DEALINGS IN THE SOFTWARE.

// Query String Utilities

'use strict';

const {
  ArrayIsArray,
  Int8Array,
  MathAbs,
  NumberIsFinite,
  ObjectKeys,
  String,
  StringPrototypeCharCodeAt,
  StringPrototypeIndexOf,
  StringPrototypeSlice,
  decodeURIComponent,
} = primordials;

const { Buffer } = require('buffer');
const {
  encodeStr,
  hexTable,
  isHexTable,
} = require('internal/querystring');
const QueryString = module.exports = {
  unescapeBuffer,
  // `unescape()` is a JS global, so we need to use a different local name
  unescape: qsUnescape,

  // `escape()` is a JS global, so we need to use a different local name
  escape: qsEscape,

  stringify,
  encode: stringify,

  parse,
  decode: parse,
};

const unhexTable = new Int8Array([
  -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, // 0 - 15
  -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, // 16 - 31
  -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, // 32 - 47
  +0, +1, +2, +3, +4, +5, +6, +7, +8, +9, -1, -1, -1, -1, -1, -1, // 48 - 63
  -1, 10, 11, 12, 13, 14, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1, // 64 - 79
  -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, // 80 - 95
  -1, 10, 11, 12, 13, 14, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1, // 96 - 111
  -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, // 112 - 127
  -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, // 128 ...
  -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
  -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
  -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
  -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
  -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
  -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
  -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,  // ... 255
]);
/**
 * A safe fast alternative to decodeURIComponent
 * @param {string} s
 * @param {boolean} decodeSpaces
 * @returns {string}
 */
function unescapeBuffer(s, decodeSpaces) {
  // No encoded bytes: latin1-copy the string without walking %XX.
  if (StringPrototypeIndexOf(s, '%') === -1) {
    if (!decodeSpaces || StringPrototypeIndexOf(s, '+') === -1)
      return Buffer.from(s, 'latin1');
  }
  const out = Buffer.allocUnsafe(s.length);
  let index = 0;
  let outIndex = 0;
  let currentChar;
  let nextChar;
  let hexHigh;
  let hexLow;
  const maxLength = s.length - 2;
  // Flag to know if some hex chars have been decoded
  let hasHex = false;
  while (index < s.length) {
    currentChar = StringPrototypeCharCodeAt(s, index);
    if (currentChar === 43 /* '+' */ && decodeSpaces) {
      out[outIndex++] = 32; // ' '
      index++;
      continue;
    }
    if (currentChar === 37 /* '%' */ && index < maxLength) {
      currentChar = StringPrototypeCharCodeAt(s, ++index);
      hexHigh = unhexTable[currentChar];
      if (!(hexHigh >= 0)) {
        out[outIndex++] = 37; // '%'
        continue;
      } else {
        nextChar = StringPrototypeCharCodeAt(s, ++index);
        hexLow = unhexTable[nextChar];
        if (!(hexLow >= 0)) {
          out[outIndex++] = 37; // '%'
          index--;
        } else {
          hasHex = true;
          currentChar = hexHigh * 16 + hexLow;
        }
      }
    }
    out[outIndex++] = currentChar;
    index++;
  }
  return hasHex ? out.slice(0, outIndex) : out;
}

/**
 * @param {string} s
 * @param {boolean} decodeSpaces
 * @returns {string}
 */
function qsUnescape(s, decodeSpaces) {
  try {
    return decodeURIComponent(s);
  } catch {
    return QueryString.unescapeBuffer(s, decodeSpaces).toString();
  }
}


// These characters do not need escaping when generating query strings:
// ! - . _ ~
// ' ( ) *
// digits
// alpha (uppercase)
// alpha (lowercase)
const noEscape = new Int8Array([
  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, // 0 - 15
  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, // 16 - 31
  0, 1, 0, 0, 0, 0, 0, 1, 1, 1, 1, 0, 0, 1, 1, 0, // 32 - 47
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, // 48 - 63
  0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, // 64 - 79
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 1, // 80 - 95
  0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, // 96 - 111
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 1, 0,  // 112 - 127
]);

/**
 * QueryString.escape() replaces encodeURIComponent()
 * @see https://www.ecma-international.org/ecma-262/5.1/#sec-15.1.3.4
 * @param {any} str
 * @returns {string}
 */
function qsEscape(str) {
  if (typeof str !== 'string') {
    if (typeof str === 'object')
      str = String(str);
    else
      str += '';
  }

  return encodeStr(str, noEscape, hexTable);
}

/**
 * @param {string | number | bigint | boolean | symbol | undefined | null} v
 * @returns {string}
 */
function stringifyPrimitive(v) {
  if (typeof v === 'string')
    return v;
  if (typeof v === 'number' && NumberIsFinite(v))
    return '' + v;
  if (typeof v === 'bigint')
    return '' + v;
  if (typeof v === 'boolean')
    return v ? 'true' : 'false';
  return '';
}

/**
 * @param {string | number | bigint | boolean} v
 * @param {(v: string) => string} encode
 * @returns {string}
 */
function encodeStringified(v, encode) {
  if (typeof v === 'string')
    return (v.length ? encode(v) : '');
  if (typeof v === 'number' && NumberIsFinite(v)) {
    // Values >= 1e21 automatically switch to scientific notation which requires
    // escaping due to the inclusion of a '+' in the output
    return (MathAbs(v) < 1e21 ? '' + v : encode('' + v));
  }
  if (typeof v === 'bigint')
    return '' + v;
  if (typeof v === 'boolean')
    return v ? 'true' : 'false';
  return '';
}

/**
 * @param {string | number | boolean | null} v
 * @param {(v: string) => string} encode
 * @returns {string}
 */
function encodeStringifiedCustom(v, encode) {
  return encode(stringifyPrimitive(v));
}

/**
 * @param {Record<string, string | number | boolean
 * | ReadonlyArray<string | number | boolean> | null>} obj
 * @param {string} [sep]
 * @param {string} [eq]
 * @param {{ encodeURIComponent?: (v: string) => string }} [options]
 * @returns {string}
 */
function stringify(obj, sep, eq, options) {
  sep ||= '&';
  eq ||= '=';

  let encode = QueryString.escape;
  if (options && typeof options.encodeURIComponent === 'function') {
    encode = options.encodeURIComponent;
  }
  const convert =
    (encode === qsEscape ? encodeStringified : encodeStringifiedCustom);

  if (obj !== null && typeof obj === 'object') {
    const keys = ObjectKeys(obj);
    const len = keys.length;
    let fields = '';
    for (let i = 0; i < len; ++i) {
      const k = keys[i];
      const v = obj[k];
      let ks = convert(k, encode);
      ks += eq;

      if (ArrayIsArray(v)) {
        const vlen = v.length;
        if (vlen === 0) continue;
        if (fields)
          fields += sep;
        for (let j = 0; j < vlen; ++j) {
          if (j)
            fields += sep;
          fields += ks;
          fields += convert(v[j], encode);
        }
      } else {
        if (fields)
          fields += sep;
        fields += ks;
        fields += convert(v, encode);
      }
    }
    return fields;
  }
  return '';
}

// Replace '+' and check for percent escapes before slicing the field.
function decodePart(str, start, end, decode, isValue, discardTail) {
  const customDecode = decode !== qsUnescape;
  let encoded = customDecode;
  let encodeCheck = 0;
  let last = start;
  let out = '';

  // A direct scan is faster for short fields. For longer fields without
  // percent escapes, indexOf skips runs of ordinary characters.
  let onlyPlus = false;
  if (!customDecode && end - start > 24) {
    const pct = StringPrototypeIndexOf(str, '%', start);
    onlyPlus = pct === -1 || pct >= end;
  }
  for (let i = start; i < end; ++i) {
    if (onlyPlus || encoded) {
      i = StringPrototypeIndexOf(str, '+', i);
      if (i === -1 || i >= end) break;
    }
    const code = StringPrototypeCharCodeAt(str, i);
    if (code === 43 /* + */) {
      if (last < i) out += StringPrototypeSlice(str, last, i);
      out += customDecode ? '%20' : ' ';
      last = i + 1;
      // As in parse(), '+' interrupts an escape in keys only.
      if (!isValue) encodeCheck = 0;
    } else if (code === 37 /* % */) {
      encodeCheck = 1;
    } else if (encodeCheck !== 0) {
      if (isHexTable[code] !== 1) encodeCheck = 0;
      else if (++encodeCheck === 3) encoded = true;
    }
  }
  if (!discardTail && last < end)
    out += StringPrototypeSlice(str, last, end);
  return encoded && out.length > 0 ? decodeStr(out, decode) : out;
}

// Find complete separators before decoding so a failed prefix can overlap
// the next match. Search for eq only within the current pair.
function parseMulti(qs, sep, eq, pairs, decode, customDecode, obj) {
  // Only pre-scan when the input cannot contain enough separators to hit maxKeys.
  const scan = pairs === -1 || qs.length < pairs * sep.length;
  const needsDecoding = customDecode || sep.length === 0 || !scan ||
    StringPrototypeIndexOf(qs, '+') !== -1 ||
    StringPrototypeIndexOf(qs, '%') !== -1;
  let pos = 0;
  while (pos < qs.length) {
    let end = sep.length === 0 ? -1 : StringPrototypeIndexOf(qs, sep, pos);
    if (end === -1) {
      // With an empty coerced eq, parse() drops the final pair when
      // there is no value fragment left after the last '+'.
      if (eq.length === 0 && StringPrototypeCharCodeAt(qs, qs.length - 1) === 43)
        break;
      end = qs.length;
    }

    if (end !== pos || eq.length === 0) {
      const pair = StringPrototypeSlice(qs, pos, end);
      const idx = StringPrototypeIndexOf(pair, eq);
      let key;
      let value;
      if (needsDecoding) {
        const keyEnd = idx === -1 ? pair.length : idx;
        key = decodePart(pair, 0, keyEnd, decode, false, false);
        // An empty coerced separator discards the last value fragment
        // after checking the entire value for percent escapes.
        value = idx === -1 ? '' :
          decodePart(pair, idx + eq.length, pair.length, decode, true, sep.length === 0);
      } else {
        key = idx === -1 ? pair : StringPrototypeSlice(pair, 0, idx);
        value = idx === -1 ? '' : StringPrototypeSlice(pair, idx + eq.length);
      }
      storeKeyVal(obj, key, value);
    }

    if (--pairs === 0) break;
    pos = end + sep.length;
  }
  return obj;
}

function addKeyVal(obj, key, value, keyEncoded, valEncoded, decode) {
  if (key.length > 0 && keyEncoded)
    key = decodeStr(key, decode);
  if (value.length > 0 && valEncoded)
    value = decodeStr(value, decode);

  storeKeyVal(obj, key, value);
}

function storeKeyVal(obj, key, value) {
  if (obj[key] === undefined) {
    obj[key] = value;
  } else {
    const curValue = obj[key];
    // A simple Array-specific property check is enough here to
    // distinguish from a string value and is faster and still safe
    // since we are generating all of the values being assigned.
    if (curValue.pop)
      curValue[curValue.length] = value;
    else
      obj[key] = [curValue, value];
  }
}

/**
 * Default querystring parser: separator '&', equals '=', native unescape.
 * Single-character separators avoid the sep/eq index state machine.
 * @param {string} qs
 * @param {Record<string, string | string[]>} obj
 * @returns {Record<string, string | string[]>}
 */
function parseAmpEq(qs, obj) {
  let pairs = 1000;
  let lastPos = 0;
  let eqPos = -1;
  let key = '';
  let value = '';
  let keyEncoded = false;
  let valEncoded = false;
  let encodeCheck = 0;
  const plusChar = ' ';
  const len = qs.length;

  for (let i = 0; i < len; ++i) {
    const code = StringPrototypeCharCodeAt(qs, i);

    if (code === 38) { // '&'
      const end = i;
      if (eqPos === -1) {
        if (lastPos < end)
          key += StringPrototypeSlice(qs, lastPos, end);
        else if (key.length === 0) {
          if (--pairs === 0)
            return obj;
          lastPos = i + 1;
          encodeCheck = 0;
          continue;
        }
      } else if (lastPos < end) {
        value += StringPrototypeSlice(qs, lastPos, end);
      }

      addKeyVal(obj, key, value, keyEncoded, valEncoded, qsUnescape);

      if (--pairs === 0)
        return obj;
      keyEncoded = false;
      valEncoded = false;
      key = '';
      value = '';
      encodeCheck = 0;
      lastPos = i + 1;
      eqPos = -1;
      continue;
    }

    if (eqPos === -1) {
      if (code === 61) { // '='
        if (lastPos < i)
          key += StringPrototypeSlice(qs, lastPos, i);
        encodeCheck = 0;
        lastPos = i + 1;
        eqPos = i;
        continue;
      }
      if (!keyEncoded) {
        if (code === 37) {
          encodeCheck = 1;
        } else if (encodeCheck > 0) {
          if (isHexTable[code] === 1) {
            if (++encodeCheck === 3)
              keyEncoded = true;
          } else {
            encodeCheck = 0;
          }
        }
      }
      if (code === 43) {
        if (lastPos < i)
          key += StringPrototypeSlice(qs, lastPos, i);
        key += plusChar;
        lastPos = i + 1;
      }
      continue;
    }

    if (code === 43) {
      if (lastPos < i)
        value += StringPrototypeSlice(qs, lastPos, i);
      value += plusChar;
      lastPos = i + 1;
    } else if (!valEncoded) {
      if (code === 37) {
        encodeCheck = 1;
      } else if (encodeCheck > 0) {
        if (isHexTable[code] === 1) {
          if (++encodeCheck === 3)
            valEncoded = true;
        } else {
          encodeCheck = 0;
        }
      }
    }
  }

  if (lastPos < len) {
    if (eqPos === -1)
      key += StringPrototypeSlice(qs, lastPos);
    else
      value += StringPrototypeSlice(qs, lastPos);
  } else if (eqPos === -1 && key.length === 0) {
    return obj;
  }

  addKeyVal(obj, key, value, keyEncoded, valEncoded, qsUnescape);
  return obj;
}

/**
 * Parse a key/val string.
 * @param {string} qs
 * @param {string} sep
 * @param {string} eq
 * @param {{
 *   maxKeys?: number,
 *   decodeURIComponent?: (v: string) => string,
 * }} [options]
 * @returns {Record<string, string | string[]>}
 */
function parse(qs, sep, eq, options) {
  const obj = { __proto__: null };

  if (typeof qs !== 'string' || qs.length === 0) {
    return obj;
  }

  // Default '&' / '=' / unescape: single-char scanner, no sep/eq arrays.
  if ((sep === undefined || sep === '&') &&
      (eq === undefined || eq === '=') &&
      QueryString.unescape === qsUnescape &&
      (!options ||
       (options.maxKeys === undefined &&
        options.decodeURIComponent === undefined))) {
    return parseAmpEq(qs, obj);
  }

  sep = sep ? String(sep) : '&';
  eq = eq ? String(eq) : '=';
  const sepLen = sep.length;
  const eqLen = eq.length;

  let pairs = 1000;
  if (options && typeof options.maxKeys === 'number') {
    // -1 is used in place of a value like Infinity for meaning
    // "unlimited pairs" because of additional checks V8 (at least as of v5.4)
    // has to do when using variables that contain values like Infinity. Since
    // `pairs` is always decremented and checked explicitly for 0, -1 works
    // effectively the same as Infinity, while providing a significant
    // performance boost.
    pairs = (options.maxKeys > 0 ? options.maxKeys : -1);
  }

  let decode = QueryString.unescape;
  if (options && typeof options.decodeURIComponent === 'function') {
    decode = options.decodeURIComponent;
  }
  const customDecode = (decode !== qsUnescape);

  if (sepLen > 1 || eqLen > 2) {
    return parseMulti(qs, sep, eq, pairs, decode, customDecode, obj);
  }

  const sepCode = sepLen === 1 ? StringPrototypeCharCodeAt(sep, 0) : -1;
  const eqCode = eqLen > 0 ? StringPrototypeCharCodeAt(eq, 0) : -1;
  const eqSecond = eqLen === 2 ? StringPrototypeCharCodeAt(eq, 1) : -1;
  if (eqLen === 2 && (sepLen === 0 || eqSecond === sepCode)) {
    return parseMulti(qs, sep, eq, pairs, decode, customDecode, obj);
  }
  const eqShift = eqLen === 2 ? 1 : 0;
  const len = qs.length;
  let lastPos = 0;
  let eqFound = eqLen === 0;
  let key = '';
  let value = '';
  let keyEncoded = customDecode;
  let valEncoded = customDecode;
  const plusChar = (customDecode ? '%20' : ' ');
  let encodeCheck = 0;
  for (let i = 0; i < len; ++i) {
    const code = StringPrototypeCharCodeAt(qs, i);

    if (code === sepCode) {
      if (!eqFound) {
        if (lastPos < i) {
          // Treat the substring as part of the key instead of the value
          key += StringPrototypeSlice(qs, lastPos, i);
        } else if (key.length === 0) {
          // We saw an empty substring between separators
          if (--pairs === 0)
            return obj;
          lastPos = i + 1;
          continue;
        }
      } else if (lastPos < i) {
        value += StringPrototypeSlice(qs, lastPos, i);
      }

      addKeyVal(obj, key, value, keyEncoded, valEncoded, decode);

      if (--pairs === 0)
        return obj;
      keyEncoded = valEncoded = customDecode;
      key = value = '';
      encodeCheck = 0;
      lastPos = i + 1;
      eqFound = eqLen === 0;
    } else if (!eqFound) {
      if (code === eqCode &&
          (eqSecond === -1 ||
           (i + 1 < len &&
            StringPrototypeCharCodeAt(qs, i + 1) === eqSecond))) {
        if (lastPos < i)
          key += StringPrototypeSlice(qs, lastPos, i);
        encodeCheck = 0;
        i += eqShift;
        lastPos = i + 1;
        eqFound = true;
        continue;
      }
      if (!keyEncoded) {
        // Try to match an (valid) encoded byte once to minimize unnecessary
        // calls to string decoding functions
        if (code === 37/* % */) {
          encodeCheck = 1;
          continue;
        } else if (encodeCheck > 0) {
          if (isHexTable[code] === 1) {
            if (++encodeCheck === 3)
              keyEncoded = true;
            continue;
          } else {
            encodeCheck = 0;
          }
        }
      }
      if (code === 43/* + */) {
        if (lastPos < i)
          key += StringPrototypeSlice(qs, lastPos, i);
        key += plusChar;
        lastPos = i + 1;
      }
    } else if (code === 43/* + */) {
      if (lastPos < i)
        value += StringPrototypeSlice(qs, lastPos, i);
      value += plusChar;
      lastPos = i + 1;
    } else if (!valEncoded) {
      // Try to match an (valid) encoded byte (once) to minimize unnecessary
      // calls to string decoding functions
      if (code === 37/* % */) {
        encodeCheck = 1;
      } else if (encodeCheck > 0) {
        if (isHexTable[code] === 1) {
          if (++encodeCheck === 3)
            valEncoded = true;
        } else {
          encodeCheck = 0;
        }
      }
    }
  }

  // Deal with any leftover key or value data
  if (lastPos < len) {
    if (!eqFound)
      key += StringPrototypeSlice(qs, lastPos);
    else if (sepLen > 0)
      value += StringPrototypeSlice(qs, lastPos);
  } else if ((!eqFound || eqLen === 0) && key.length === 0) {
    // We ended on an empty substring
    return obj;
  }

  addKeyVal(obj, key, value, keyEncoded, valEncoded, decode);

  return obj;
}


/**
 * V8 does not optimize functions with try-catch blocks, so we isolate them here
 * to minimize the damage (Note: no longer true as of V8 5.4 -- but still will
 * not be inlined).
 * @param {string} s
 * @param {(v: string) => string} decoder
 * @returns {string}
 */
function decodeStr(s, decoder) {
  try {
    return decoder(s);
  } catch {
    return QueryString.unescape(s, true);
  }
}
