'use strict';

// A userland equivalent of the subset of Node.js core's `primordials` that
// this package uses.
//
// Node.js core captures references to built-in functions and prototypes at
// startup so that internal code is not affected by user code that later
// modifies globals (e.g. `Array.prototype.push = ...`). This module does the
// same at module load time, under the same names core uses, so that the code
// can be vendored into Node.js core unchanged.
//
// The implementation of uncurryThis(), makeSafe() and the Safe* collections
// follows lib/internal/per_context/primordials.js in Node.js core.

const {
  defineProperty: ReflectDefineProperty,
  getOwnPropertyDescriptor: ReflectGetOwnPropertyDescriptor,
  getPrototypeOf: ReflectGetPrototypeOf,
  ownKeys: ReflectOwnKeys,
} = Reflect;

// `uncurryThis` is equivalent to `func => Function.prototype.call.bind(func)`.
const { bind, call } = Function.prototype;
const uncurryThis = bind.bind(call);

const FunctionPrototypeCall = uncurryThis(call);

// %TypedArray%, the prototype of the typed array constructors.
const TypedArray = ReflectGetPrototypeOf(Uint8Array);

// %IteratorPrototype%, which is Iterator.prototype.
const IteratorPrototype =
  ReflectGetPrototypeOf(ReflectGetPrototypeOf([][Symbol.iterator]()));

const MapIteratorPrototypeNext =
  uncurryThis(ReflectGetPrototypeOf(new Map().entries()).next);

const SetIteratorPrototypeNext =
  uncurryThis(ReflectGetPrototypeOf(new Set().values()).next);

const ArrayPrototypeForEach = uncurryThis(Array.prototype.forEach);

const createSafeIterator = (factory, next) => {
  class SafeIterator {
    constructor(iterable) {
      this._iterator = factory(iterable);
    }
    next() {
      return next(this._iterator);
    }
    [Symbol.iterator]() {
      return this;
    }
  }
  Object.setPrototypeOf(SafeIterator.prototype, null);
  Object.freeze(SafeIterator.prototype);
  Object.freeze(SafeIterator);
  return SafeIterator;
};

const copyProps = (src, dest) => {
  ArrayPrototypeForEach(ReflectOwnKeys(src), (key) => {
    if (!ReflectGetOwnPropertyDescriptor(dest, key)) {
      ReflectDefineProperty(
        dest,
        key,
        { __proto__: null, ...ReflectGetOwnPropertyDescriptor(src, key) });
    }
  });
};

const makeSafe = (unsafe, safe, next) => {
  if (next) {
    const dummy = new unsafe();
    ArrayPrototypeForEach(ReflectOwnKeys(unsafe.prototype), (key) => {
      if (!ReflectGetOwnPropertyDescriptor(safe.prototype, key)) {
        const desc = ReflectGetOwnPropertyDescriptor(unsafe.prototype, key);
        if (
          typeof desc.value === 'function' &&
          desc.value.length === 0 &&
          FunctionPrototypeCall(desc.value, dummy)?.next === next
        ) {
          const createIterator = uncurryThis(desc.value);
          const SafeIterator = createSafeIterator(createIterator, next);
          desc.value = function() {
            return new SafeIterator(this);
          };
        }
        ReflectDefineProperty(safe.prototype, key, { __proto__: null, ...desc });
      }
    });
  } else {
    copyProps(unsafe.prototype, safe.prototype);
  }
  copyProps(unsafe, safe);

  Object.setPrototypeOf(safe.prototype, null);
  Object.freeze(safe.prototype);
  Object.freeze(safe);
  return safe;
};

const SafeMap = makeSafe(
  Map,
  class SafeMap extends Map {},
  MapIteratorPrototypeNext,
);
const SafeSet = makeSafe(
  Set,
  class SafeSet extends Set {},
  SetIteratorPrototypeNext,
);
const SafeWeakMap = makeSafe(
  WeakMap,
  class SafeWeakMap extends WeakMap {},
);
const SafeFinalizationRegistry = makeSafe(
  FinalizationRegistry,
  class SafeFinalizationRegistry extends FinalizationRegistry {},
);
const SafeWeakRef = makeSafe(
  WeakRef,
  class SafeWeakRef extends WeakRef {},
);
const SafeWeakSet = makeSafe(
  WeakSet,
  class SafeWeakSet extends WeakSet {},
);

const primordials = {
  __proto__: null,

  Array,
  ArrayBuffer,
  ArrayIsArray: Array.isArray,
  ArrayPrototypeIncludes: uncurryThis(Array.prototype.includes),
  ArrayPrototypeIndexOf: uncurryThis(Array.prototype.indexOf),
  ArrayPrototypeJoin: uncurryThis(Array.prototype.join),
  ArrayPrototypeMap: uncurryThis(Array.prototype.map),
  ArrayPrototypePop: uncurryThis(Array.prototype.pop),
  ArrayPrototypePush: uncurryThis(Array.prototype.push),
  ArrayPrototypeShift: uncurryThis(Array.prototype.shift),
  ArrayPrototypeSlice: uncurryThis(Array.prototype.slice),
  ArrayPrototypeSort: uncurryThis(Array.prototype.sort),
  ArrayPrototypeSplice: uncurryThis(Array.prototype.splice),
  ArrayPrototypeToSpliced: uncurryThis(Array.prototype.toSpliced),
  ArrayPrototypeUnshift: uncurryThis(Array.prototype.unshift),
  BigInt,
  BigInt64Array,
  BigIntPrototypeToString: uncurryThis(BigInt.prototype.toString),
  BigUint64Array,
  DataView,
  DataViewPrototypeGetBuffer:
    uncurryThis(ReflectGetOwnPropertyDescriptor(DataView.prototype, 'buffer').get),
  DataViewPrototypeGetByteLength:
    uncurryThis(ReflectGetOwnPropertyDescriptor(DataView.prototype, 'byteLength').get),
  DataViewPrototypeGetByteOffset:
    uncurryThis(ReflectGetOwnPropertyDescriptor(DataView.prototype, 'byteOffset').get),
  DataViewPrototypeGetFloat64: uncurryThis(DataView.prototype.getFloat64),
  DataViewPrototypeGetInt32: uncurryThis(DataView.prototype.getInt32),
  DataViewPrototypeGetUint32: uncurryThis(DataView.prototype.getUint32),
  DataViewPrototypeSetFloat64: uncurryThis(DataView.prototype.setFloat64),
  DataViewPrototypeSetInt32: uncurryThis(DataView.prototype.setInt32),
  DataViewPrototypeSetUint32: uncurryThis(DataView.prototype.setUint32),
  Error,
  ErrorCaptureStackTrace: Error.captureStackTrace,
  Float64Array,
  FunctionPrototypeCall,
  Int32Array,
  IteratorPrototype,
  JSONStringify: JSON.stringify,
  MapIteratorPrototypeNext,
  MapPrototypeClear: uncurryThis(Map.prototype.clear),
  MapPrototypeDelete: uncurryThis(Map.prototype.delete),
  MapPrototypeEntries: uncurryThis(Map.prototype.entries),
  MapPrototypeGet: uncurryThis(Map.prototype.get),
  MapPrototypeKeys: uncurryThis(Map.prototype.keys),
  MapPrototypeSet: uncurryThis(Map.prototype.set),
  MapPrototypeValues: uncurryThis(Map.prototype.values),
  MathAbs: Math.abs,
  MathCeil: Math.ceil,
  MathClz32: Math.clz32,
  MathE: Math.E,
  MathFloor: Math.floor,
  MathImul: Math.imul,
  MathLog: Math.log,
  MathMax: Math.max,
  MathMin: Math.min,
  MathRandom: Math.random,
  MathRound: Math.round,
  MathSqrt: Math.sqrt,
  MathTrunc: Math.trunc,
  Number,
  NumberIsInteger: Number.isInteger,
  NumberIsNaN: Number.isNaN,
  NumberMAX_SAFE_INTEGER: Number.MAX_SAFE_INTEGER,
  NumberMIN_SAFE_INTEGER: Number.MIN_SAFE_INTEGER,
  ObjectCreate: Object.create,
  ObjectDefineProperty: Object.defineProperty,
  ObjectFreeze: Object.freeze,
  ObjectIs: Object.is,
  ObjectSetPrototypeOf: Object.setPrototypeOf,
  RangeError,
  RegExp,
  RegExpPrototypeExec: uncurryThis(RegExp.prototype.exec),
  RegExpPrototypeGetDotAll:
    uncurryThis(ReflectGetOwnPropertyDescriptor(RegExp.prototype, 'dotAll').get),
  RegExpPrototypeGetIgnoreCase:
    uncurryThis(ReflectGetOwnPropertyDescriptor(RegExp.prototype, 'ignoreCase').get),
  RegExpPrototypeGetMultiline:
    uncurryThis(ReflectGetOwnPropertyDescriptor(RegExp.prototype, 'multiline').get),
  RegExpPrototypeGetSource:
    uncurryThis(ReflectGetOwnPropertyDescriptor(RegExp.prototype, 'source').get),
  RegExpPrototypeGetUnicode:
    uncurryThis(ReflectGetOwnPropertyDescriptor(RegExp.prototype, 'unicode').get),
  RegExpPrototypeGetUnicodeSets:
    uncurryThis(ReflectGetOwnPropertyDescriptor(RegExp.prototype, 'unicodeSets').get),
  SafeFinalizationRegistry,
  SafeMap,
  SafeSet,
  SafeWeakMap,
  SafeWeakRef,
  SafeWeakSet,
  Set,
  SetIteratorPrototypeNext,
  SetPrototypeAdd: uncurryThis(Set.prototype.add),
  SetPrototypeValues: uncurryThis(Set.prototype.values),
  String,
  StringFromCharCode: String.fromCharCode,
  StringPrototypeCharCodeAt: uncurryThis(String.prototype.charCodeAt),
  StringPrototypeEndsWith: uncurryThis(String.prototype.endsWith),
  StringPrototypeIncludes: uncurryThis(String.prototype.includes),
  StringPrototypeIndexOf: uncurryThis(String.prototype.indexOf),
  StringPrototypeReplaceAll: uncurryThis(String.prototype.replaceAll),
  StringPrototypeSlice: uncurryThis(String.prototype.slice),
  StringPrototypeSplit: uncurryThis(String.prototype.split),
  StringPrototypeStartsWith: uncurryThis(String.prototype.startsWith),
  StringPrototypeToLowerCase: uncurryThis(String.prototype.toLowerCase),
  Symbol,
  SymbolDispose: Symbol.dispose,
  SymbolFor: Symbol.for,
  SymbolIterator: Symbol.iterator,
  SymbolKeyFor: Symbol.keyFor,
  SymbolToStringTag: Symbol.toStringTag,
  TypeError,
  TypedArrayPrototypeCopyWithin: uncurryThis(TypedArray.prototype.copyWithin),
  TypedArrayPrototypeFill: uncurryThis(TypedArray.prototype.fill),
  TypedArrayPrototypeGetBuffer:
    uncurryThis(ReflectGetOwnPropertyDescriptor(TypedArray.prototype, 'buffer').get),
  TypedArrayPrototypeGetByteLength:
    uncurryThis(ReflectGetOwnPropertyDescriptor(TypedArray.prototype, 'byteLength').get),
  TypedArrayPrototypeGetByteOffset:
    uncurryThis(ReflectGetOwnPropertyDescriptor(TypedArray.prototype, 'byteOffset').get),
  TypedArrayPrototypeSet: uncurryThis(TypedArray.prototype.set),
  TypedArrayPrototypeSlice: uncurryThis(TypedArray.prototype.slice),
  TypedArrayPrototypeSort: uncurryThis(TypedArray.prototype.sort),
  TypedArrayPrototypeSubarray: uncurryThis(TypedArray.prototype.subarray),
  Uint16Array,
  Uint32Array,
  Uint8Array,
};

module.exports = Object.freeze(primordials);
