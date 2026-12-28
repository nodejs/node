'use strict';

// An implementation of the WHATWG Encoding Standard
// https://encoding.spec.whatwg.org

const {
  Boolean,
  ObjectDefineProperties,
  ObjectGetOwnPropertyDescriptors,
  ObjectSetPrototypeOf,
  ObjectValues,
  SafeMap,
  StringPrototypeCharCodeAt,
  StringPrototypeSlice,
  Symbol,
  SymbolToStringTag,
  TypedArrayPrototypeGetByteLength,
  Uint8Array,
} = primordials;

const { FastBuffer } = require('internal/buffer');

const {
  ERR_ENCODING_NOT_SUPPORTED,
  ERR_INVALID_ARG_TYPE,
  ERR_INVALID_THIS,
  ERR_NO_ICU,
} = require('internal/errors').codes;
const kSingleByte = Symbol('single-byte');
const kDoubleByte = Symbol('double-byte');
const kHandle = Symbol('handle');
const kFlags = Symbol('flags');
const kEncoding = Symbol('encoding');
const kDecoder = Symbol('decoder');
const kChunk = Symbol('chunk');
const kFatal = Symbol('kFatal');
const kUTF8FastPath = Symbol('kUTF8FastPath');
const kIgnoreBOM = Symbol('kIgnoreBOM');

const { isSinglebyteEncoding, createSinglebyteDecoder } = require('internal/encoding/single-byte');
const { unfinishedBytesUtf8, mergePrefixUtf8 } = require('internal/encoding/util');

const {
  getConstructorOf,
  customInspectSymbol: inspect,
  kEmptyObject,
  kEnumerableProperty,
} = require('internal/util');

const {
  isAnyArrayBuffer,
  isArrayBufferView,
  isUint8Array,
} = require('internal/util/types');

const {
  validateString,
  validateObject,
  kValidateObjectAllowObjectsAndNull,
} = require('internal/validators');

const { hasIntl } = internalBinding('config');
const binding = internalBinding('encoding_binding');
const {
  encodeIntoResults,
  encodeUtf8String,
  decodeUTF8,
} = binding;

function validateDecoder(obj) {
  if (obj == null || obj[kDecoder] !== true)
    throw new ERR_INVALID_THIS('TextDecoder');
}

const CONVERTER_FLAGS_FLUSH = 0x1;
const CONVERTER_FLAGS_FATAL = 0x2;
const CONVERTER_FLAGS_IGNORE_BOM = 0x4;

const empty = new FastBuffer();

const encodings = new SafeMap([
  ['unicode-1-1-utf-8', 'utf-8'],
  ['unicode11utf8', 'utf-8'],
  ['unicode20utf8', 'utf-8'],
  ['utf8', 'utf-8'],
  ['utf-8', 'utf-8'],
  ['x-unicode20utf8', 'utf-8'],
  ['866', 'ibm866'],
  ['cp866', 'ibm866'],
  ['csibm866', 'ibm866'],
  ['ibm866', 'ibm866'],
  ['csisolatin2', 'iso-8859-2'],
  ['iso-8859-2', 'iso-8859-2'],
  ['iso-ir-101', 'iso-8859-2'],
  ['iso8859-2', 'iso-8859-2'],
  ['iso88592', 'iso-8859-2'],
  ['iso_8859-2', 'iso-8859-2'],
  ['iso_8859-2:1987', 'iso-8859-2'],
  ['l2', 'iso-8859-2'],
  ['latin2', 'iso-8859-2'],
  ['csisolatin3', 'iso-8859-3'],
  ['iso-8859-3', 'iso-8859-3'],
  ['iso-ir-109', 'iso-8859-3'],
  ['iso8859-3', 'iso-8859-3'],
  ['iso88593', 'iso-8859-3'],
  ['iso_8859-3', 'iso-8859-3'],
  ['iso_8859-3:1988', 'iso-8859-3'],
  ['l3', 'iso-8859-3'],
  ['latin3', 'iso-8859-3'],
  ['csisolatin4', 'iso-8859-4'],
  ['iso-8859-4', 'iso-8859-4'],
  ['iso-ir-110', 'iso-8859-4'],
  ['iso8859-4', 'iso-8859-4'],
  ['iso88594', 'iso-8859-4'],
  ['iso_8859-4', 'iso-8859-4'],
  ['iso_8859-4:1988', 'iso-8859-4'],
  ['l4', 'iso-8859-4'],
  ['latin4', 'iso-8859-4'],
  ['csisolatincyrillic', 'iso-8859-5'],
  ['cyrillic', 'iso-8859-5'],
  ['iso-8859-5', 'iso-8859-5'],
  ['iso-ir-144', 'iso-8859-5'],
  ['iso8859-5', 'iso-8859-5'],
  ['iso88595', 'iso-8859-5'],
  ['iso_8859-5', 'iso-8859-5'],
  ['iso_8859-5:1988', 'iso-8859-5'],
  ['arabic', 'iso-8859-6'],
  ['asmo-708', 'iso-8859-6'],
  ['csiso88596e', 'iso-8859-6'],
  ['csiso88596i', 'iso-8859-6'],
  ['csisolatinarabic', 'iso-8859-6'],
  ['ecma-114', 'iso-8859-6'],
  ['iso-8859-6', 'iso-8859-6'],
  ['iso-8859-6-e', 'iso-8859-6'],
  ['iso-8859-6-i', 'iso-8859-6'],
  ['iso-ir-127', 'iso-8859-6'],
  ['iso8859-6', 'iso-8859-6'],
  ['iso88596', 'iso-8859-6'],
  ['iso_8859-6', 'iso-8859-6'],
  ['iso_8859-6:1987', 'iso-8859-6'],
  ['csisolatingreek', 'iso-8859-7'],
  ['ecma-118', 'iso-8859-7'],
  ['elot_928', 'iso-8859-7'],
  ['greek', 'iso-8859-7'],
  ['greek8', 'iso-8859-7'],
  ['iso-8859-7', 'iso-8859-7'],
  ['iso-ir-126', 'iso-8859-7'],
  ['iso8859-7', 'iso-8859-7'],
  ['iso88597', 'iso-8859-7'],
  ['iso_8859-7', 'iso-8859-7'],
  ['iso_8859-7:1987', 'iso-8859-7'],
  ['sun_eu_greek', 'iso-8859-7'],
  ['csiso88598e', 'iso-8859-8'],
  ['csisolatinhebrew', 'iso-8859-8'],
  ['hebrew', 'iso-8859-8'],
  ['iso-8859-8', 'iso-8859-8'],
  ['iso-8859-8-e', 'iso-8859-8'],
  ['iso-ir-138', 'iso-8859-8'],
  ['iso8859-8', 'iso-8859-8'],
  ['iso88598', 'iso-8859-8'],
  ['iso_8859-8', 'iso-8859-8'],
  ['iso_8859-8:1988', 'iso-8859-8'],
  ['visual', 'iso-8859-8'],
  ['csiso88598i', 'iso-8859-8-i'],
  ['iso-8859-8-i', 'iso-8859-8-i'],
  ['logical', 'iso-8859-8-i'],
  ['csisolatin6', 'iso-8859-10'],
  ['iso-8859-10', 'iso-8859-10'],
  ['iso-ir-157', 'iso-8859-10'],
  ['iso8859-10', 'iso-8859-10'],
  ['iso885910', 'iso-8859-10'],
  ['l6', 'iso-8859-10'],
  ['latin6', 'iso-8859-10'],
  ['iso-8859-13', 'iso-8859-13'],
  ['iso8859-13', 'iso-8859-13'],
  ['iso885913', 'iso-8859-13'],
  ['iso-8859-14', 'iso-8859-14'],
  ['iso8859-14', 'iso-8859-14'],
  ['iso885914', 'iso-8859-14'],
  ['csisolatin9', 'iso-8859-15'],
  ['iso-8859-15', 'iso-8859-15'],
  ['iso8859-15', 'iso-8859-15'],
  ['iso885915', 'iso-8859-15'],
  ['iso_8859-15', 'iso-8859-15'],
  ['l9', 'iso-8859-15'],
  ['iso-8859-16', 'iso-8859-16'],
  ['cskoi8r', 'koi8-r'],
  ['koi', 'koi8-r'],
  ['koi8', 'koi8-r'],
  ['koi8-r', 'koi8-r'],
  ['koi8_r', 'koi8-r'],
  ['koi8-ru', 'koi8-u'],
  ['koi8-u', 'koi8-u'],
  ['csmacintosh', 'macintosh'],
  ['mac', 'macintosh'],
  ['macintosh', 'macintosh'],
  ['x-mac-roman', 'macintosh'],
  ['dos-874', 'windows-874'],
  ['iso-8859-11', 'windows-874'],
  ['iso8859-11', 'windows-874'],
  ['iso885911', 'windows-874'],
  ['tis-620', 'windows-874'],
  ['windows-874', 'windows-874'],
  ['cp1250', 'windows-1250'],
  ['windows-1250', 'windows-1250'],
  ['x-cp1250', 'windows-1250'],
  ['cp1251', 'windows-1251'],
  ['windows-1251', 'windows-1251'],
  ['x-cp1251', 'windows-1251'],
  ['ansi_x3.4-1968', 'windows-1252'],
  ['ascii', 'windows-1252'],
  ['cp1252', 'windows-1252'],
  ['cp819', 'windows-1252'],
  ['csisolatin1', 'windows-1252'],
  ['ibm819', 'windows-1252'],
  ['iso-8859-1', 'windows-1252'],
  ['iso-ir-100', 'windows-1252'],
  ['iso8859-1', 'windows-1252'],
  ['iso88591', 'windows-1252'],
  ['iso_8859-1', 'windows-1252'],
  ['iso_8859-1:1987', 'windows-1252'],
  ['l1', 'windows-1252'],
  ['latin1', 'windows-1252'],
  ['us-ascii', 'windows-1252'],
  ['windows-1252', 'windows-1252'],
  ['x-cp1252', 'windows-1252'],
  ['cp1253', 'windows-1253'],
  ['windows-1253', 'windows-1253'],
  ['x-cp1253', 'windows-1253'],
  ['cp1254', 'windows-1254'],
  ['csisolatin5', 'windows-1254'],
  ['iso-8859-9', 'windows-1254'],
  ['iso-ir-148', 'windows-1254'],
  ['iso8859-9', 'windows-1254'],
  ['iso88599', 'windows-1254'],
  ['iso_8859-9', 'windows-1254'],
  ['iso_8859-9:1989', 'windows-1254'],
  ['l5', 'windows-1254'],
  ['latin5', 'windows-1254'],
  ['windows-1254', 'windows-1254'],
  ['x-cp1254', 'windows-1254'],
  ['cp1255', 'windows-1255'],
  ['windows-1255', 'windows-1255'],
  ['x-cp1255', 'windows-1255'],
  ['cp1256', 'windows-1256'],
  ['windows-1256', 'windows-1256'],
  ['x-cp1256', 'windows-1256'],
  ['cp1257', 'windows-1257'],
  ['windows-1257', 'windows-1257'],
  ['x-cp1257', 'windows-1257'],
  ['cp1258', 'windows-1258'],
  ['windows-1258', 'windows-1258'],
  ['x-cp1258', 'windows-1258'],
  ['x-mac-cyrillic', 'x-mac-cyrillic'],
  ['x-mac-ukrainian', 'x-mac-cyrillic'],
  ['chinese', 'gbk'],
  ['csgb2312', 'gbk'],
  ['csiso58gb231280', 'gbk'],
  ['gb2312', 'gbk'],
  ['gb_2312', 'gbk'],
  ['gb_2312-80', 'gbk'],
  ['gbk', 'gbk'],
  ['iso-ir-58', 'gbk'],
  ['x-gbk', 'gbk'],
  ['gb18030', 'gb18030'],
  ['big5', 'big5'],
  ['big5-hkscs', 'big5'],
  ['cn-big5', 'big5'],
  ['csbig5', 'big5'],
  ['x-x-big5', 'big5'],
  ['cseucpkdfmtjapanese', 'euc-jp'],
  ['euc-jp', 'euc-jp'],
  ['x-euc-jp', 'euc-jp'],
  ['csiso2022jp', 'iso-2022-jp'],
  ['iso-2022-jp', 'iso-2022-jp'],
  ['csshiftjis', 'shift_jis'],
  ['ms932', 'shift_jis'],
  ['ms_kanji', 'shift_jis'],
  ['shift-jis', 'shift_jis'],
  ['shift_jis', 'shift_jis'],
  ['sjis', 'shift_jis'],
  ['windows-31j', 'shift_jis'],
  ['x-sjis', 'shift_jis'],
  ['cseuckr', 'euc-kr'],
  ['csksc56011987', 'euc-kr'],
  ['euc-kr', 'euc-kr'],
  ['iso-ir-149', 'euc-kr'],
  ['korean', 'euc-kr'],
  ['ks_c_5601-1987', 'euc-kr'],
  ['ks_c_5601-1989', 'euc-kr'],
  ['ksc5601', 'euc-kr'],
  ['ksc_5601', 'euc-kr'],
  ['windows-949', 'euc-kr'],
  ['csiso2022kr', 'replacement'],
  ['hz-gb-2312', 'replacement'],
  ['iso-2022-cn', 'replacement'],
  ['iso-2022-cn-ext', 'replacement'],
  ['iso-2022-kr', 'replacement'],
  ['replacement', 'replacement'],
  ['unicodefffe', 'utf-16be'],
  ['utf-16be', 'utf-16be'],
  ['csunicode', 'utf-16le'],
  ['iso-10646-ucs-2', 'utf-16le'],
  ['ucs-2', 'utf-16le'],
  ['unicode', 'utf-16le'],
  ['unicodefeff', 'utf-16le'],
  ['utf-16le', 'utf-16le'],
  ['utf-16', 'utf-16le'],
  ['x-user-defined', 'x-user-defined'],
]);

// Unfortunately, String.prototype.trim also removes non-ascii whitespace,
// so we have to do this manually
function trimAsciiWhitespace(label) {
  let s = 0;
  let e = label.length;
  while (s < e && (
    label[s] === '\u0009' ||
    label[s] === '\u000a' ||
    label[s] === '\u000c' ||
    label[s] === '\u000d' ||
    label[s] === '\u0020')) {
    s++;
  }
  while (e > s && (
    label[e - 1] === '\u0009' ||
    label[e - 1] === '\u000a' ||
    label[e - 1] === '\u000c' ||
    label[e - 1] === '\u000d' ||
    label[e - 1] === '\u0020')) {
    e--;
  }
  return StringPrototypeSlice(label, s, e);
}

function getEncodingFromLabel(label) {
  const enc = encodings.get(label);
  if (enc !== undefined) return enc;
  return encodings.get(trimAsciiWhitespace(label.toLowerCase()));
}

let lazyInspect;

// Maximum string length handled by the reusable scratch buffer.
const kSmallEncodeLength = 32;
let smallEncodeScratch;
// V8 keeps typed arrays up to this many bytes on the JS heap
// (JSTypedArray::kMaxSizeInHeap = 64).
const kOnHeapEncodeLength = 64;
let onHeapEncodeScratch;

function encodeSmallViaScratch(input) {
  smallEncodeScratch ??= new Uint8Array(kSmallEncodeLength * 3);
  const scratch = smallEncodeScratch;
  const res = binding.encodeInto(input, scratch);
  const written = res >= 0 ? res : encodeIntoResults[1];
  const result = new Uint8Array(written);
  for (let i = 0; i < written; i++) {
    result[i] = scratch[i];
  }
  return result;
}

function encodeOnHeapViaScratch(input) {
  const scratch = onHeapEncodeScratch ??= new Uint8Array(kOnHeapEncodeLength);
  // Returns a new Uint8Array when the output does not fit in the scratch.
  const written = encodeUtf8String(input, scratch);
  if (typeof written !== 'number') return written;
  const result = new Uint8Array(written);
  for (let i = 0; i < written; i++) {
    result[i] = scratch[i];
  }
  return result;
}

class TextEncoder {
  #encoding = 'utf-8';

  #encode(input) {
    if (typeof input !== 'string') {
      input = `${input}`;
    }
    const len = input.length;
    if (len === 0) {
      return new Uint8Array(0);
    }
    if (len <= kOnHeapEncodeLength) {
      const c0 = StringPrototypeCharCodeAt(input, 0);
      if (c0 <= 0x7f) {
        const result = new Uint8Array(len);
        result[0] = c0;
        for (let i = 1; i < len; i++) {
          const c = StringPrototypeCharCodeAt(input, i);
          if (c > 0x7f) {
            return len <= kSmallEncodeLength ?
              encodeSmallViaScratch(input) :
              encodeOnHeapViaScratch(input);
          }
          result[i] = c;
        }
        return result;
      }
      return len <= kSmallEncodeLength ?
        encodeSmallViaScratch(input) :
        encodeOnHeapViaScratch(input);
    }
    return encodeUtf8String(input);
  }

  #encodeInto(input, dest) {
    if (input.length === 0) {
      return { read: 0, written: 0 };
    }

    const res = binding.encodeInto(input, dest);
    if (res >= 0) {
      return { read: res, written: res };
    }
    // We need to read from the binding here since the buffer gets refreshed
    // from the snapshot.
    const { 0: read, 1: written } = encodeIntoResults;
    return { read, written };
  }

  get encoding() {
    return this.#encoding;
  }

  encode(input = '') {
    return this.#encode(input);
  }

  encodeInto(src, dest) {
    if (typeof src !== 'string') validateString(src, 'src');
    if (!isUint8Array(dest))
      throw new ERR_INVALID_ARG_TYPE('dest', 'Uint8Array', dest);

    return this.#encodeInto(src, dest);
  }

  [inspect](depth, opts) {
    if (typeof depth === 'number' && depth < 0)
      return this;
    const ctor = getConstructorOf(this);
    const obj = { __proto__: {
      constructor: ctor === null ? TextEncoder : ctor,
    } };
    obj.encoding = this.#encoding;
    // Lazy to avoid circular dependency
    lazyInspect ??= require('internal/util/inspect').inspect;
    return lazyInspect(obj, opts);
  }
}

ObjectDefineProperties(
  TextEncoder.prototype, {
    'encode': kEnumerableProperty,
    'encodeInto': kEnumerableProperty,
    'encoding': kEnumerableProperty,
    [SymbolToStringTag]: { __proto__: null, configurable: true, value: 'TextEncoder' },
  });

function parseInput(input) {
  if (isArrayBufferView(input)) {
    try {
      return new FastBuffer(input.buffer, input.byteOffset, input.byteLength);
    } catch {
      return empty;
    }
  } else if (isAnyArrayBuffer(input)) {
    try {
      return new FastBuffer(input);
    } catch {
      return empty;
    }
  } else {
    throw new ERR_INVALID_ARG_TYPE('input', ['ArrayBuffer', 'ArrayBufferView'], input);
  }
}

let icuDecode, icuGetConverter;
if (hasIntl) {
  ;({
    decode: icuDecode,
    getConverter: icuGetConverter,
  } = internalBinding('icu'));
}

const kBOMSeen = Symbol('BOM seen');

let StringDecoder;
function lazyStringDecoder() {
  if (StringDecoder === undefined)
    ({ StringDecoder } = require('string_decoder'));
  return StringDecoder;
}

function decodeUTF8Stream(self, input, stream, chunk, ignoreBom) {
  if (chunk === null && stream && isUint8Array(input)) {
    const len = TypedArrayPrototypeGetByteLength(input);
    if (len === 0) return '';
    if (input[len - 1] < 0x80 || unfinishedBytesUtf8(input, len) === 0) {
      try {
        const res = decodeUTF8(input, ignoreBom, self[kFatal]);
        self[kBOMSeen] ||= true;
        return res;
      } catch (e) {
        self[kBOMSeen] = false;
        throw e;
      }
    }
  }

  let u = input === undefined ? empty : parseInput(input);
  if (u.length === 0 && stream) return ''; // no state change
  let prefix;
  if (chunk !== null) {
    const merged = mergePrefixUtf8(u, chunk);
    if (u.length < 3) {
      u = merged; // Might be unfinished, but fully consumed old u
    } else {
      prefix = merged; // Stops at complete chunk
      const add = prefix.length - chunk.length;
      if (add > 0) u = u.subarray(add);
    }

    self[kChunk] = null;
  }

  if (stream) {
    const trail = unfinishedBytesUtf8(u, u.length);
    if (trail > 0) {
      const tail = new Uint8Array(trail);
      const offset = u.length - trail;
      for (let i = 0; i < trail; i++) {
        tail[i] = u[offset + i];
      }
      self[kChunk] = tail;
      if (!prefix && trail === u.length) return ''; // No further state change
      u = u.subarray(0, offset);
    }
  }

  try {
    const fatal = self[kFatal];
    const res = prefix ?
      decodeUTF8(prefix, ignoreBom, fatal) + decodeUTF8(u, true, fatal) :
      decodeUTF8(u, ignoreBom, fatal);

    // "BOM seen" is set on the current decode call only if it did not error,
    // in "serialize I/O queue" after decoding
    // We don't get here if we had no complete data to process,
    // and we don't want BOM processing after that if streaming
    if (stream && !self[kBOMSeen]) self[kBOMSeen] = true;

    return res;
  } catch (e) {
    // Reset the decoder state on errors
    self[kChunk] = null;
    self[kBOMSeen] = false;
    throw e;
  }
}

function decodeSlow(self, input, options) {
  validateDecoder(self);
  if (options !== undefined) {
    validateObject(options, 'options', kValidateObjectAllowObjectsAndNull);
  }
  if (input === undefined) input = empty;

  if (self[kSingleByte]) return self[kSingleByte](parseInput(input));

  const stream = options?.stream;
  if (self[kDoubleByte]) return self[kDoubleByte](parseInput(input), stream);

  if (hasIntl) {
    const flags = stream ? 0 : CONVERTER_FLAGS_FLUSH;
    return icuDecode(self[kHandle], input, flags, self[kEncoding]);
  }

  input = parseInput(input);

  let result = stream ? self[kHandle].write(input) : self[kHandle].end(input);

  if (result.length > 0 && !self[kBOMSeen] && !self[kIgnoreBOM]) {
    // If the very first result in the stream is a BOM, and we are not
    // explicitly told to ignore it, then we discard it.
    if (result[0] === '\ufeff') {
      result = StringPrototypeSlice(result, 1);
    }
    self[kBOMSeen] = true;
  }

  if (!stream) self[kBOMSeen] = false;

  return result;
}

class TextDecoder {
  constructor(encoding = 'utf-8', options = kEmptyObject) {
    if (typeof encoding !== 'string') encoding = `${encoding}`;
    if (options !== kEmptyObject) {
      validateObject(options, 'options', kValidateObjectAllowObjectsAndNull);
    }

    const enc = getEncodingFromLabel(encoding);
    if (enc === undefined)
      throw new ERR_ENCODING_NOT_SUPPORTED(encoding);

    let flags = 0;
    let fatal = false;
    let ignoreBOM = false;
    if (options !== null && options !== kEmptyObject) {
      if (options.fatal) {
        flags |= CONVERTER_FLAGS_FATAL;
        fatal = true;
      }
      if (options.ignoreBOM) {
        flags |= CONVERTER_FLAGS_IGNORE_BOM;
        ignoreBOM = true;
      }
    }

    this[kDecoder] = true;
    this[kFlags] = flags;
    this[kEncoding] = enc;
    this[kIgnoreBOM] = ignoreBOM;
    this[kFatal] = fatal;
    this[kUTF8FastPath] = false;
    this[kHandle] = undefined;
    this[kSingleByte] = undefined; // Does not care about streaming or BOM
    this[kDoubleByte] = undefined;
    this[kChunk] = null; // A copy of previous streaming tail or null
    this[kBOMSeen] = false;

    if (enc === 'utf-8') {
      this[kUTF8FastPath] = true;
    } else if (isSinglebyteEncoding(enc)) {
      this[kSingleByte] = createSinglebyteDecoder(enc, fatal);
    } else if (hasIntl && (enc === 'euc-kr' || enc === 'shift_jis')) {
      const { createDoubleByteDecoder } = require('internal/encoding/double-byte');
      this[kDoubleByte] = createDoubleByteDecoder(enc, fatal);
    } else {
      this.#prepareConverter(); // Need to throw early if we don't support the encoding
    }
  }

  #prepareConverter() {
    if (hasIntl) {
      let icuEncoding = this[kEncoding];
      if (icuEncoding === 'gbk') icuEncoding = 'gb18030'; // 10.1.1. GBK's decoder is gb18030's decoder
      const handle = icuGetConverter(icuEncoding, this[kFlags]);
      if (handle === undefined)
        throw new ERR_ENCODING_NOT_SUPPORTED(this[kEncoding]);
      this[kHandle] = handle;
    } else if (this[kEncoding] === 'utf-16le') {
      if (this[kFatal]) throw new ERR_NO_ICU('"fatal" option');
      this[kHandle] = new (lazyStringDecoder())(this[kEncoding]);
    } else {
      throw new ERR_ENCODING_NOT_SUPPORTED(this[kEncoding]);
    }
  }

  decode(input = undefined, options = undefined) {
    if (this == null || this[kUTF8FastPath] !== true) {
      return decodeSlow(this, input, options);
    }

    let stream = false;
    if (options !== undefined && options !== null) {
      if (typeof options !== 'object' && typeof options !== 'function') {
        validateObject(options, 'options', kValidateObjectAllowObjectsAndNull);
      }
      stream = Boolean(options.stream);
    }

    const chunk = this[kChunk];
    const ignoreBom = this[kIgnoreBOM] || this[kBOMSeen];
    if (!stream) {
      this[kBOMSeen] &&= false;
      if (chunk === null) {
        if (input === undefined) return '';
        return decodeUTF8(input, ignoreBom, this[kFatal]);
      }
    }

    return decodeUTF8Stream(this, input, stream, chunk, ignoreBom);
  }
}

// Mix in some shared properties.
const sharedProperties = ObjectGetOwnPropertyDescriptors({
  get encoding() {
    validateDecoder(this);
    return this[kEncoding];
  },

  get fatal() {
    validateDecoder(this);
    return (this[kFlags] & CONVERTER_FLAGS_FATAL) === CONVERTER_FLAGS_FATAL;
  },

  get ignoreBOM() {
    validateDecoder(this);
    return (this[kFlags] & CONVERTER_FLAGS_IGNORE_BOM) ===
              CONVERTER_FLAGS_IGNORE_BOM;
  },

  [inspect](depth, opts) {
    validateDecoder(this);
    if (typeof depth === 'number' && depth < 0)
      return this;
    const constructor = getConstructorOf(this) || TextDecoder;
    const obj = { __proto__: { constructor } };
    obj.encoding = this.encoding;
    obj.fatal = this.fatal;
    obj.ignoreBOM = this.ignoreBOM;
    if (opts.showHidden) {
      obj[kFlags] = this[kFlags];
      obj[kHandle] = this[kHandle];
    }
    // Lazy to avoid circular dependency
    const { inspect } = require('internal/util/inspect');
    return `${constructor.name} ${inspect(obj)}`;
  },
});
const propertiesValues = ObjectValues(sharedProperties);
for (let i = 0; i < propertiesValues.length; i++) {
  // We want to use null-prototype objects to not rely on globally mutable
  // %Object.prototype%.
  ObjectSetPrototypeOf(propertiesValues[i], null);
}
sharedProperties[inspect].enumerable = false;

ObjectDefineProperties(TextDecoder.prototype, {
  decode: kEnumerableProperty,
  ...sharedProperties,
  [SymbolToStringTag]: {
    __proto__: null,
    configurable: true,
    value: 'TextDecoder',
  },
});

// A lazily created TextDecoder for the common case of decoding UTF-8 with
// the default options, shared between internal modules.
let utf8Decoder;
function getUtf8Decoder() {
  utf8Decoder ??= new TextDecoder();
  return utf8Decoder;
}

module.exports = {
  getEncodingFromLabel,
  getUtf8Decoder,
  TextDecoder,
  TextEncoder,
};
