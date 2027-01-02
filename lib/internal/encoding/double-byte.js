'use strict';

// Refs: https://encoding.spec.whatwg.org/#euc-kr-decoder
// Refs: https://encoding.spec.whatwg.org/#shift_jis-decoder

const {
  SafeMap,
  StringPrototypeCharCodeAt,
  StringPrototypeIncludes,
  StringPrototypeSplit,
  TypedArrayPrototypeFill,
  TypedArrayPrototypeSet,
  Uint16Array,
} = primordials;

const { isAscii } = require('buffer');
const { FastBuffer } = require('internal/buffer');
const {
  ERR_ENCODING_INVALID_ENCODED_DATA,
  ERR_ENCODING_NOT_SUPPORTED,
} = require('internal/errors').codes;
const { isBigEndian } = internalBinding('os');
const { decode, getConverter } = internalBinding('icu');

const kInvalid = 0xfffd;
const kLead = 0xffff; // Not a character, so not in any index

// ICU has every pair of these encodings, but its converters differ from the
// standard for single bytes and invalid input. So only the pairs are used.
const encodings = {
  '__proto__': null,
  'euc-kr': {
    converter: 'windows-949',
    privateUse: false, // ICU has pairs here that the standard does not have
    single: (byte) => (byte > 0x80 && byte < 0xff ? kLead : kInvalid),
  },
  'shift_jis': {
    converter: 'shift_jis',
    privateUse: true,
    single: (byte) => {
      if (byte === 0x80) return byte;
      if (byte > 0xa0 && byte < 0xe0) return 0xff61 - 0xa1 + byte;
      return byte === 0xa0 || byte > 0xfc ? kInvalid : kLead;
    },
  },
};

const tables = new SafeMap();

// Has the single bytes first, then 256 entries for the pairs of each lead byte.
function getTable(encoding) {
  let table = tables.get(encoding);
  if (table !== undefined) return table;

  const { converter: name, privateUse, single } = encodings[encoding];
  const converter = getConverter(name, 0);
  if (converter === undefined) throw new ERR_ENCODING_NOT_SUPPORTED(encoding);

  table = TypedArrayPrototypeFill(new Uint16Array(0x10000), kInvalid);
  const row = new FastBuffer(0x100 * 3);
  for (let byte = 0; byte < 0x100; byte++) {
    table[byte] = byte < 0x80 ? byte : single(byte);
    if (table[byte] !== kLead) continue;

    // A line feed is never a trail byte, so each pair ends up on its own line.
    for (let i = 0; i < 0x100; i++) {
      row[i * 3] = byte;
      row[i * 3 + 1] = i < 0x40 ? 0x20 : i;
      row[i * 3 + 2] = 0x0a;
    }
    const lines = StringPrototypeSplit(decode(converter, row, 1, encoding), '\n');
    for (let i = 0x40; i < 0x100; i++) {
      const code = StringPrototypeCharCodeAt(lines[i], 0);
      const isPrivateUse = code >= 0xe000 && code <= 0xf8ff;
      if (lines[i].length === 1 && (privateUse || !isPrivateUse)) table[(byte << 8) + i] = code;
    }
  }
  tables.set(encoding, table);
  return table;
}

// Shared, because allocating the output for each call is slower than decoding.
const units = new Uint16Array(4096);
const unitBytes = new FastBuffer(units.buffer);

let lastLead = 0;

// A lead byte at the end of the input is not decoded, but put in lastLead.
function decodePairs(table, input) {
  const last = input.length - 1;
  const max = units.length - 1;
  let string = '';
  let i = 0;
  lastLead = 0;
  while (i <= last) {
    let length = 0;
    while (i < last && length < max) {
      const byte = input[i++];
      let code = byte;
      if (byte >= 0x80) {
        code = table[byte];
        if (code === kLead) {
          const trail = input[i++];
          code = table[(byte << 8) + trail];
          // An ASCII byte after an invalid lead byte is decoded on its own.
          if (code === kInvalid && trail < 0x80) i--;
        }
      }
      units[length++] = code;
    }
    if (i === last) {
      const byte = input[i++];
      const code = table[byte];
      if (code === kLead) lastLead = byte;
      else units[length++] = code;
    }
    if (isBigEndian) unitBytes.swap16();
    string += unitBytes.ucs2Slice(0, length * 2);
  }
  return string;
}

function createDoubleByteDecoder(encoding, fatal) {
  const table = getTable(encoding);
  let lead = 0; // Kept from the previous chunk

  // Expects type-checked Buffer input
  return (buf, stream) => {
    if (lead === 0 && isAscii(buf)) return buf.latin1Slice();

    let input = buf;
    if (lead !== 0) {
      input = new FastBuffer(buf.length + 1);
      input[0] = lead;
      TypedArrayPrototypeSet(input, buf, 1);
    }

    let string = decodePairs(table, input);
    lead = stream ? lastLead : 0;
    if (!stream && lastLead !== 0) string += '\ufffd';

    if (fatal && StringPrototypeIncludes(string, '\ufffd')) {
      lead = 0;
      throw new ERR_ENCODING_INVALID_ENCODED_DATA(encoding, undefined);
    }
    return string;
  };
}

module.exports = { createDoubleByteDecoder };
