'use strict';

const {
  ArrayBufferPrototypeGetDetached,
  BigInt,
  DataViewPrototypeGetBuffer,
  NumberIsInteger,
  NumberIsSafeInteger,
  ObjectDefineProperty,
  ReflectApply,
  SafeWeakMap,
  StringPrototypeIncludes,
  TypeError,
  TypedArrayPrototypeGetBuffer,
} = primordials;

const {
  Buffer,
} = require('buffer');

const {
  isArrayBuffer,
  isArrayBufferView,
  isDataView,
} = require('internal/util/types');

const {
  charIsSigned,
  getRawPointer,
  kFastArguments,
  kFastBufferInvoke,
  uintptrMax,
} = internalBinding('ffi');

const {
  codes: {
    ERR_FFI_LIBRARY_CLOSED,
  },
} = require('internal/errors');

const U64_MAX = 0xFFFFFFFFFFFFFFFFn;
const I64_MAX = 0x7FFFFFFFFFFFFFFFn;
const I64_MIN = -0x8000000000000000n;
const fastLibraryStates = new SafeWeakMap();

// These ranges mirror ToFFIArgument in src/ffi/types.cc. V8's Fast API
// exposes narrow integers as 32-bit values and uses truncating BigInt
// conversions, so the public FFI ranges must be checked before the raw call.
const fastIntegerTypeInfo = {
  __proto__: null,
  char: charIsSigned ?
    { kind: 'number', min: -128, max: 127, label: 'an int8' } :
    { kind: 'number', min: 0, max: 255, label: 'a uint8' },
  int8: { kind: 'number', min: -128, max: 127, label: 'an int8' },
  uint8: { kind: 'number', min: 0, max: 255, label: 'a uint8' },
  int16: { kind: 'number', min: -32768, max: 32767, label: 'an int16' },
  uint16: { kind: 'number', min: 0, max: 65535, label: 'a uint16' },
  int32: { kind: 'number', min: -2147483648, max: 2147483647, label: 'an int32' },
  uint32: { kind: 'number', min: 0, max: 4294967295, label: 'a uint32' },
  int64: { kind: 'bigint', min: I64_MIN, max: I64_MAX, label: 'an int64' },
  uint64: { kind: 'bigint', min: 0n, max: U64_MAX, label: 'a uint64' },

  // Alternative spellings.
  i8: { kind: 'number', min: -128, max: 127, label: 'an int8' },
  u8: { kind: 'number', min: 0, max: 255, label: 'a uint8' },
  bool: { kind: 'number', min: 0, max: 255, label: 'a uint8' },
  i16: { kind: 'number', min: -32768, max: 32767, label: 'an int16' },
  u16: { kind: 'number', min: 0, max: 65535, label: 'a uint16' },
  i32: { kind: 'number', min: -2147483648, max: 2147483647, label: 'an int32' },
  u32: { kind: 'number', min: 0, max: 4294967295, label: 'a uint32' },
  i64: { kind: 'bigint', min: I64_MIN, max: I64_MAX, label: 'an int64' },
  u64: { kind: 'bigint', min: 0n, max: U64_MAX, label: 'a uint64' },
};

function throwFFIArgError(msg) {
  // eslint-disable-next-line no-restricted-syntax
  const err = new TypeError(msg);
  err.code = 'ERR_INVALID_ARG_VALUE';
  throw err;
}

function throwFFIArgCountError(expected, actual) {
  throwFFIArgError(
    `Invalid argument count: expected ${expected}, got ${actual}`);
}

// Argument conversion kinds, resolved once per signature so the per-call path
// only branches on a small integer instead of re-resolving type names.
const kFastArgNumber = 0;
const kFastArgBigInt = 1;
const kFastArgPointer = 2;

// Objects read on every call are class instances rather than null-prototype
// literals: V8 creates `{ __proto__: null }` literals in dictionary mode, which
// turns each property load in the call path into a hash lookup. Only own
// fields are ever read, so the prototype chain is never consulted.
class FastArgInfo {
  constructor(kind, min, max, label) {
    this.kind = kind;
    this.min = min;
    this.max = max;
    this.label = label;
  }
}

class FastLibraryState {
  constructor() {
    this.closed = false;
  }
}

class StringConversionState {
  constructor() {
    this.buffers = [];
    this.depth = 0;
  }
}

const fastPointerArgInfo = new FastArgInfo(kFastArgPointer, 0n, uintptrMax, '');

// Pointer-like public types. They all accept BigInt addresses, null/undefined,
// strings, and ArrayBuffer-backed memory, mirroring ToFFIArgument in
// src/ffi/types.cc.
function isFastPointerType(type) {
  return type === 'pointer' || type === 'ptr' || type === 'function' ||
         type === 'buffer' || type === 'arraybuffer' ||
         type === 'string' || type === 'str';
}

// Returns null for types that V8 converts without JS-side validation.
function getFastArgInfo(type) {
  const info = fastIntegerTypeInfo[type];
  if (info !== undefined) {
    return new FastArgInfo(
      info.kind === 'bigint' ? kFastArgBigInt : kFastArgNumber,
      info.min, info.max, info.label);
  }
  return isFastPointerType(type) ? fastPointerArgInfo : null;
}

function convertFastBigIntArg(info, value, index) {
  // The native Fast API expects BigInt for 64-bit integer arguments.
  if (typeof value === 'number') {
    if (!NumberIsSafeInteger(value) || (info.min === 0n && value < 0)) {
      throwFFIArgError(`Argument ${index} must be ${info.label}`);
    }
    return BigInt(value);
  }
  if (typeof value !== 'bigint' || value < info.min || value > info.max) {
    throwFFIArgError(`Argument ${index} must be ${info.label}`);
  }
  return value;
}

function enterStringConversion(state) {
  if (state.buffers[state.depth] === undefined) {
    state.buffers[state.depth] = [];
  }
  state.depth++;
}

function exitStringConversion(state) {
  state.depth--;
}

function getStringConversionPointer(state, value, index) {
  const size = value.length * 3 + 1;
  const buffers = state.buffers[state.depth - 1];
  let entry = buffers[index];
  if (StringPrototypeIncludes(value, '\0')) {
    throwFFIArgError(`Argument ${index} must not contain null bytes`);
  }
  if (entry === undefined || entry.buffer.length < size) {
    const buffer = Buffer.allocUnsafe(size);
    entry = {
      __proto__: null,
      buffer,
      pointer: getRawPointer(buffer),
    };
    buffers[index] = entry;
  }

  const buffer = entry.buffer;
  const written = buffer.write(value, 0, size - 1, 'utf8');
  buffer[written] = 0;
  return entry.pointer;
}

function getRawPointerArg(value, index) {
  let buffer;
  let isView = false;
  if (isArrayBuffer(value)) {
    buffer = value;
  } else if (isArrayBufferView(value)) {
    isView = true;
    buffer = isDataView(value) ?
      DataViewPrototypeGetBuffer(value) :
      TypedArrayPrototypeGetBuffer(value);
  }

  if (buffer !== undefined && isArrayBuffer(buffer) &&
      ArrayBufferPrototypeGetDetached(buffer)) {
    throwFFIArgError(isView ?
      `Argument ${index} is an ArrayBufferView backed by a detached ArrayBuffer` :
      `Argument ${index} is a detached ArrayBuffer`);
  }

  return getRawPointer(value);
}

function convertPointerArg(value, stringState, index) {
  if (typeof value === 'bigint') {
    if (value < 0n || value > uintptrMax) {
      throwFFIArgError(
        `Argument ${index} must be a non-negative pointer bigint`);
    }
    return value;
  }
  if (value === null || value === undefined) {
    return 0n;
  }
  if (typeof value === 'string') {
    return getStringConversionPointer(stringState, value, index);
  }
  if (isArrayBufferView(value) || isArrayBuffer(value)) {
    return getRawPointerArg(value, index);
  }
  // Pointer-like values (e.g. BigInt addresses) are passed through, matching
  // ToFFIArgument in src/ffi/types.cc and the single-argument fast path.
  return value;
}

// `info` is null when the argument needs no JS-side conversion. This is kept
// small so TurboFan inlines it into every wrapper; the less common BigInt and
// pointer conversions live in convertFastNonNumberArg.
function convertFastArg(info, value, stringState, index) {
  if (info === null) return value;
  if (info.kind === kFastArgNumber) {
    // V8's Fast API widens narrow integers to 32 bits, so the public FFI
    // range must be checked before the raw call.
    if (typeof value !== 'number' || !NumberIsInteger(value) ||
        value < info.min || value > info.max) {
      throwFFIArgError(`Argument ${index} must be ${info.label}`);
    }
    return value;
  }
  return convertFastNonNumberArg(info, value, stringState, index);
}

function convertFastNonNumberArg(info, value, stringState, index) {
  if (info.kind === kFastArgBigInt) {
    return convertFastBigIntArg(info, value, index);
  }
  return convertPointerArg(value, stringState, index);
}

function isFastStringArg(info, value) {
  return info !== null && info.kind === kFastArgPointer &&
         typeof value === 'string';
}

function inheritMetadata(wrapper, rawFn, nargs) {
  ObjectDefineProperty(wrapper, 'name', {
    __proto__: null, value: rawFn.name, configurable: true,
  });
  ObjectDefineProperty(wrapper, 'length', {
    __proto__: null, value: nargs, configurable: true,
  });
  ObjectDefineProperty(wrapper, 'pointer', {
    __proto__: null, value: rawFn.pointer,
    writable: true, configurable: true, enumerable: true,
  });
  return wrapper;
}

function markFastLibraryClosed(owner) {
  const state = fastLibraryStates.get(owner);
  if (state !== undefined) {
    state.closed = true;
  }
}

function throwIfFastLibraryClosed(state) {
  if (state.closed) {
    throw new ERR_FFI_LIBRARY_CLOSED();
  }
}

// Calls that pass a JS string to a pointer-like parameter encode it into a
// reusable per-function buffer. Those buffers must stay valid for the whole
// native call, including reentrant calls, so this path tracks nesting depth.
// It is already dominated by string encoding, so it uses a generic loop.
function invokeWithStringConversions(rawFn, infos, stringState, args) {
  enterStringConversion(stringState);
  try {
    for (let i = 0; i < args.length; i++) {
      args[i] = convertFastArg(infos[i], args[i], stringState, i);
    }
    return ReflectApply(rawFn, undefined, args);
  } finally {
    exitStringConversion(stringState);
  }
}

// Builds a wrapper whose parameter list matches the signature exactly. In the
// benchmark/ffi suite, sharing one fixed eight-parameter wrapper across
// arities, or using rest parameters with Reflect.apply, was several times
// slower than exact-arity wrappers. V8 caps Fast API calls at eight
// parameters, so 0..8 covers every eligible signature.
function buildFastWrapper(rawFn, infos, state, stringState, hasPointerArg) {
  const nargs = infos.length;
  const i0 = infos[0] ?? null;
  const i1 = infos[1] ?? null;
  const i2 = infos[2] ?? null;
  const i3 = infos[3] ?? null;
  const i4 = infos[4] ?? null;
  const i5 = infos[5] ?? null;
  const i6 = infos[6] ?? null;
  const i7 = infos[7] ?? null;
  const s = stringState;
  switch (nargs) {
    // Single-argument signatures are wrapped directly by
    // wrapWithRawPointerConversions().
    case 2:
      return { invoke(a0, a1) {
        throwIfFastLibraryClosed(state);
        if (arguments.length !== 2) {
          throwFFIArgCountError(2, arguments.length);
        }
        if (hasPointerArg &&
            (isFastStringArg(i0, a0) || isFastStringArg(i1, a1))) {
          return invokeWithStringConversions(rawFn, infos, s, [a0, a1]);
        }
        return rawFn(convertFastArg(i0, a0, s, 0),
                     convertFastArg(i1, a1, s, 1));
      } }.invoke;
    case 3:
      return { invoke(a0, a1, a2) {
        throwIfFastLibraryClosed(state);
        if (arguments.length !== 3) {
          throwFFIArgCountError(3, arguments.length);
        }
        if (hasPointerArg &&
            (isFastStringArg(i0, a0) || isFastStringArg(i1, a1) ||
             isFastStringArg(i2, a2))) {
          return invokeWithStringConversions(rawFn, infos, s, [a0, a1, a2]);
        }
        return rawFn(convertFastArg(i0, a0, s, 0),
                     convertFastArg(i1, a1, s, 1),
                     convertFastArg(i2, a2, s, 2));
      } }.invoke;
    case 0:
      return { invoke() {
        throwIfFastLibraryClosed(state);
        if (arguments.length !== 0) {
          throwFFIArgCountError(0, arguments.length);
        }
        return rawFn();
      } }.invoke;
    case 4:
      return { invoke(a0, a1, a2, a3) {
        throwIfFastLibraryClosed(state);
        if (arguments.length !== 4) {
          throwFFIArgCountError(4, arguments.length);
        }
        if (hasPointerArg &&
            (isFastStringArg(i0, a0) || isFastStringArg(i1, a1) ||
             isFastStringArg(i2, a2) || isFastStringArg(i3, a3))) {
          return invokeWithStringConversions(
            rawFn, infos, s, [a0, a1, a2, a3]);
        }
        return rawFn(convertFastArg(i0, a0, s, 0),
                     convertFastArg(i1, a1, s, 1),
                     convertFastArg(i2, a2, s, 2),
                     convertFastArg(i3, a3, s, 3));
      } }.invoke;
    case 5:
      return { invoke(a0, a1, a2, a3, a4) {
        throwIfFastLibraryClosed(state);
        if (arguments.length !== 5) {
          throwFFIArgCountError(5, arguments.length);
        }
        if (hasPointerArg &&
            (isFastStringArg(i0, a0) || isFastStringArg(i1, a1) ||
             isFastStringArg(i2, a2) || isFastStringArg(i3, a3) ||
             isFastStringArg(i4, a4))) {
          return invokeWithStringConversions(
            rawFn, infos, s, [a0, a1, a2, a3, a4]);
        }
        return rawFn(convertFastArg(i0, a0, s, 0),
                     convertFastArg(i1, a1, s, 1),
                     convertFastArg(i2, a2, s, 2),
                     convertFastArg(i3, a3, s, 3),
                     convertFastArg(i4, a4, s, 4));
      } }.invoke;
    case 6:
      return { invoke(a0, a1, a2, a3, a4, a5) {
        throwIfFastLibraryClosed(state);
        if (arguments.length !== 6) {
          throwFFIArgCountError(6, arguments.length);
        }
        if (hasPointerArg &&
            (isFastStringArg(i0, a0) || isFastStringArg(i1, a1) ||
             isFastStringArg(i2, a2) || isFastStringArg(i3, a3) ||
             isFastStringArg(i4, a4) || isFastStringArg(i5, a5))) {
          return invokeWithStringConversions(
            rawFn, infos, s, [a0, a1, a2, a3, a4, a5]);
        }
        return rawFn(convertFastArg(i0, a0, s, 0),
                     convertFastArg(i1, a1, s, 1),
                     convertFastArg(i2, a2, s, 2),
                     convertFastArg(i3, a3, s, 3),
                     convertFastArg(i4, a4, s, 4),
                     convertFastArg(i5, a5, s, 5));
      } }.invoke;
    case 7:
      return { invoke(a0, a1, a2, a3, a4, a5, a6) {
        throwIfFastLibraryClosed(state);
        if (arguments.length !== 7) {
          throwFFIArgCountError(7, arguments.length);
        }
        if (hasPointerArg &&
            (isFastStringArg(i0, a0) || isFastStringArg(i1, a1) ||
             isFastStringArg(i2, a2) || isFastStringArg(i3, a3) ||
             isFastStringArg(i4, a4) || isFastStringArg(i5, a5) ||
             isFastStringArg(i6, a6))) {
          return invokeWithStringConversions(
            rawFn, infos, s, [a0, a1, a2, a3, a4, a5, a6]);
        }
        return rawFn(convertFastArg(i0, a0, s, 0),
                     convertFastArg(i1, a1, s, 1),
                     convertFastArg(i2, a2, s, 2),
                     convertFastArg(i3, a3, s, 3),
                     convertFastArg(i4, a4, s, 4),
                     convertFastArg(i5, a5, s, 5),
                     convertFastArg(i6, a6, s, 6));
      } }.invoke;
    case 8:
      return { invoke(a0, a1, a2, a3, a4, a5, a6, a7) {
        throwIfFastLibraryClosed(state);
        if (arguments.length !== 8) {
          throwFFIArgCountError(8, arguments.length);
        }
        if (hasPointerArg &&
            (isFastStringArg(i0, a0) || isFastStringArg(i1, a1) ||
             isFastStringArg(i2, a2) || isFastStringArg(i3, a3) ||
             isFastStringArg(i4, a4) || isFastStringArg(i5, a5) ||
             isFastStringArg(i6, a6) || isFastStringArg(i7, a7))) {
          return invokeWithStringConversions(
            rawFn, infos, s, [a0, a1, a2, a3, a4, a5, a6, a7]);
        }
        return rawFn(convertFastArg(i0, a0, s, 0),
                     convertFastArg(i1, a1, s, 1),
                     convertFastArg(i2, a2, s, 2),
                     convertFastArg(i3, a3, s, 3),
                     convertFastArg(i4, a4, s, 4),
                     convertFastArg(i5, a5, s, 5),
                     convertFastArg(i6, a6, s, 6),
                     convertFastArg(i7, a7, s, 7));
      } }.invoke;
    default:
      // Unreachable for signatures accepted by IsFastCallEligible(); kept as
      // a correct, if slower, fallback.
      return { invoke(...args) {
        throwIfFastLibraryClosed(state);
        if (args.length !== nargs) {
          throwFFIArgCountError(nargs, args.length);
        }
        for (let i = 0; i < nargs; i++) {
          if (isFastStringArg(infos[i], args[i])) {
            return invokeWithStringConversions(rawFn, infos, s, args);
          }
        }
        for (let i = 0; i < nargs; i++) {
          args[i] = convertFastArg(infos[i], args[i], s, i);
        }
        return ReflectApply(rawFn, undefined, args);
      } }.invoke;
  }
}

// Concise methods do not have [[Construct]], unlike function expressions.
// Keep wrappers non-constructible to match the native FFI functions.
function wrapWithRawPointerConversions(rawFn, argumentTypes, owner) {
  if (rawFn === undefined || rawFn === null) {
    return rawFn;
  }
  if (argumentTypes === undefined) {
    argumentTypes = rawFn[kFastArguments];
  }
  if (argumentTypes === undefined) {
    return rawFn;
  }

  let state = fastLibraryStates.get(owner);
  if (state === undefined) {
    state = new FastLibraryState();
    fastLibraryStates.set(owner, state);
  }

  const stringState = new StringConversionState();

  const nargs = argumentTypes.length;
  const infos = [];
  let hasPointerArg = false;
  for (let i = 0; i < nargs; i++) {
    const info = getFastArgInfo(argumentTypes[i]);
    infos[i] = info;
    if (info !== null && info.kind === kFastArgPointer) {
      hasPointerArg = true;
    }
  }

  let wrapper;
  if (nargs === 1 && infos[0] !== null &&
      infos[0].kind === kFastArgPointer) {
    // A Buffer/ArrayBuffer passed to a single pointer-like parameter can use
    // the Buffer-aware Fast API entrypoint and skip JS pointer extraction.
    const fastBufferInvoke = rawFn[kFastBufferInvoke];
    wrapper = { invoke(a0) {
      throwIfFastLibraryClosed(state);
      if (arguments.length !== 1) {
        throwFFIArgCountError(1, arguments.length);
      }
      if (typeof a0 === 'string') {
        enterStringConversion(stringState);
        try {
          return rawFn(convertPointerArg(a0, stringState, 0));
        } finally {
          exitStringConversion(stringState);
        }
      }
      if (fastBufferInvoke !== undefined &&
          (isArrayBufferView(a0) || isArrayBuffer(a0))) {
        return fastBufferInvoke(a0);
      }
      return rawFn(convertPointerArg(a0, stringState, 0));
    } }.invoke;
  } else if (nargs === 1) {
    const info0 = infos[0];
    wrapper = { invoke(a0) {
      throwIfFastLibraryClosed(state);
      if (arguments.length !== 1) {
        throwFFIArgCountError(1, arguments.length);
      }
      return rawFn(convertFastArg(info0, a0, stringState, 0));
    } }.invoke;
  } else {
    wrapper = buildFastWrapper(rawFn, infos, state, stringState, hasPointerArg);
  }

  return inheritMetadata(wrapper, rawFn, nargs);
}

module.exports = {
  markFastLibraryClosed,
  wrapWithRawPointerConversions,
};
