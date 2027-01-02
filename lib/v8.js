// Copyright (c) 2014, StrongLoop Inc.
//
// Permission to use, copy, modify, and/or distribute this software for any
// purpose with or without fee is hereby granted, provided that the above
// copyright notice and this permission notice appear in all copies.
//
// THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
// WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
// MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
// ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
// WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
// ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
// OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.

'use strict';

const {
  Array,
  ArrayBufferIsView,
  ArrayBufferPrototypeGetByteLength,
  BigInt64Array,
  BigUint64Array,
  DataView,
  Error,
  Float16Array,
  Float32Array,
  Float64Array,
  Int16Array,
  Int32Array,
  Int8Array,
  JSONParse,
  ObjectDefineProperty,
  ObjectPrototypeToString,
  SymbolDispose,
  TypedArrayPrototypeSet,
  Uint16Array,
  Uint32Array,
  Uint8Array,
  Uint8ClampedArray,
} = primordials;

const { Buffer } = require('buffer');
const { isArrayBuffer, isNativeError } = require('internal/util/types');
const {
  validateString,
  validateOneOf,
  validateUint32,
  validateInteger,
} = require('internal/validators');
const {
  Serializer,
  Deserializer,
  // TODO: Use ArrayBufferPrototypeGetImmutable once V8 unflags the getter.
  // Keep returning false for SharedArrayBuffer.
  isImmutableArrayBuffer,
  setTreatDOMExceptionsAsHostObjects,
} = internalBinding('serdes');
const {
  messaging_clone_symbol,
  messaging_deserialize_symbol,
} = internalBinding('symbols');
const {
  namespace: startupSnapshot,
} = require('internal/v8/startup_snapshot');
const {
  normalizeHeapProfileOptions,
} = require('internal/v8/heap_profile');
const {
  normalizeCpuProfileOptions,
} = require('internal/v8/cpu_profiler');

const {
  hasInspector,
  hasOpenSSL,
} = internalBinding('config');

let profiler = {};
if (hasInspector) {
  profiler = internalBinding('profiler');
}

const assert = require('internal/assert');
const {
  codes: {
    ERR_HEAP_PROFILE_NOT_STARTED,
    ERR_INVALID_STATE,
  },
} = require('internal/errors');
const { inspect } = require('internal/util/inspect');
const { FastBuffer } = require('internal/buffer');
const { getValidatedPath } = require('internal/fs/utils');
const {
  createHeapSnapshotStream,
  triggerHeapSnapshot,
} = internalBinding('heap_utils');
const {
  HeapSnapshotStream,
  getHeapSnapshotOptions,
  queryObjects,
} = require('internal/heap_utils');
const promiseHooks = require('internal/promise_hooks');
const { getOptionValue } = require('internal/options');

/**
 * Generates a snapshot of the current V8 heap
 * and writes it to a JSON file.
 * @param {string} [filename]
 * @param {{
 *   exposeInternals?: boolean,
 *   exposeNumericValues?: boolean
 * }} [options]
 * @returns {string}
 */
function writeHeapSnapshot(filename, options) {
  if (filename !== undefined) {
    filename = getValidatedPath(filename);
  }
  const optionArray = getHeapSnapshotOptions(options);
  return triggerHeapSnapshot(filename, optionArray);
}

/**
 * Generates a snapshot of the current V8 heap
 * and returns a Readable Stream.
 * @param {{
 *   exposeInternals?: boolean,
 *   exposeNumericValues?: boolean
 * }} [options]
 * @returns {import('./stream.js').Readable}
 */
function getHeapSnapshot(options) {
  const optionArray = getHeapSnapshotOptions(options);
  const handle = createHeapSnapshotStream(optionArray);
  assert(handle);
  return new HeapSnapshotStream(handle);
}

// We need to get the buffer from the binding at the callsite since
// it's re-initialized after deserialization.
const binding = internalBinding('v8');

const {
  cachedDataVersionTag,
  setFlagsFromString: _setFlagsFromString,
  startCpuProfile: _startCpuProfile,
  stopCpuProfile: _stopCpuProfile,
  startHeapProfile: _startHeapProfile,
  stopHeapProfile: _stopHeapProfile,
  setHeapProfileSampleInterval: _setHeapProfileSampleInterval,
  getHeapProfileSamples: _getHeapProfileSamples,
  isStringOneByteRepresentation: _isStringOneByteRepresentation,
  updateHeapStatisticsBuffer,
  updateHeapSpaceStatisticsBuffer,
  updateHeapCodeStatisticsBuffer,
  setHeapSnapshotNearHeapLimit: _setHeapSnapshotNearHeapLimit,
  setHeapProfileNearHeapLimit: _setHeapProfileNearHeapLimit,

  // Properties for heap statistics buffer extraction.
  kTotalHeapSizeIndex,
  kTotalHeapSizeExecutableIndex,
  kTotalPhysicalSizeIndex,
  kTotalAvailableSize,
  kUsedHeapSizeIndex,
  kHeapSizeLimitIndex,
  kDoesZapGarbageIndex,
  kMallocedMemoryIndex,
  kPeakMallocedMemoryIndex,
  kNumberOfNativeContextsIndex,
  kNumberOfDetachedContextsIndex,
  kTotalGlobalHandlesSizeIndex,
  kUsedGlobalHandlesSizeIndex,
  kExternalMemoryIndex,
  kTotalAllocatedBytes,

  // Properties for heap spaces statistics buffer extraction.
  kHeapSpaces,
  kSpaceSizeIndex,
  kSpaceUsedSizeIndex,
  kSpaceAvailableSizeIndex,
  kPhysicalSpaceSizeIndex,

  // Properties for heap code statistics buffer extraction.
  kCodeAndMetadataSizeIndex,
  kBytecodeAndMetadataSizeIndex,
  kExternalScriptSourceSizeIndex,
  kCPUProfilerMetaDataSizeIndex,

  heapStatisticsBuffer,
  heapCodeStatisticsBuffer,
  heapSpaceStatisticsBuffer,
  getCppHeapStatistics: _getCppHeapStatistics,
  detailLevel,
} = binding;

const kNumberOfHeapSpaces = kHeapSpaces.length;

/**
 * Sets V8 command-line flags.
 * @param {string} flags
 * @returns {void}
 */
function setFlagsFromString(flags) {
  validateString(flags, 'flags');
  _setFlagsFromString(flags);
}

class SyncCPUProfileHandle {
  #id = null;
  #stopped = false;

  constructor(id) {
    this.#id = id;
  }

  stop() {
    if (this.#stopped) {
      return;
    }
    this.#stopped = true;
    return _stopCpuProfile(this.#id);
  };

  [SymbolDispose]() {
    this.stop();
  }
}

class SyncHeapProfileHandle {
  #stopped = false;

  setSampleInterval(sampleInterval) {
    validateInteger(sampleInterval, 'sampleInterval', 1);
    if (this.#stopped) {
      throw new ERR_HEAP_PROFILE_NOT_STARTED();
    }
    _setHeapProfileSampleInterval(sampleInterval);
  }

  getSamples() {
    if (this.#stopped) {
      throw new ERR_HEAP_PROFILE_NOT_STARTED();
    }
    return _getHeapProfileSamples();
  }

  stop() {
    if (this.#stopped) {
      return;
    }
    this.#stopped = true;
    return _stopHeapProfile();
  };

  [SymbolDispose]() {
    this.stop();
  }
}

/**
 * Starting CPU Profile.
 * @param {object} [options]
 * @param {number} [options.sampleInterval]
 * @param {number} [options.maxBufferSize]
 * @returns {SyncCPUProfileHandle}
 */
function startCpuProfile(options) {
  const {
    samplingIntervalMicros,
    maxSamples,
  } = normalizeCpuProfileOptions(options);
  const id = _startCpuProfile(samplingIntervalMicros, maxSamples);
  return new SyncCPUProfileHandle(id);
}

/**
 * Starting Heap Profile.
 * @param {object} [options]
 * @param {number} [options.sampleInterval]
 * @param {number} [options.stackDepth]
 * @param {boolean} [options.forceGC]
 * @param {boolean} [options.includeObjectsCollectedByMajorGC]
 * @param {boolean} [options.includeObjectsCollectedByMinorGC]
 * @returns {SyncHeapProfileHandle}
 */
function startHeapProfile(options) {
  const { sampleInterval, stackDepth, flags } =
    normalizeHeapProfileOptions(options);
  _startHeapProfile(sampleInterval, stackDepth, flags);
  return new SyncHeapProfileHandle();
}

/**
 * Return whether this string uses one byte as underlying representation or not.
 * @param {string} content
 * @returns {boolean}
 */
function isStringOneByteRepresentation(content) {
  validateString(content, 'content');
  return _isStringOneByteRepresentation(content);
}


/**
 * Gets the current V8 heap statistics.
 * @returns {{
 *   total_heap_size: number;
 *   total_heap_size_executable: number;
 *   total_physical_size: number;
 *   total_available_size: number;
 *   used_heap_size: number;
 *   heap_size_limit: number;
 *   malloced_memory: number;
 *   peak_malloced_memory: number;
 *   does_zap_garbage: number;
 *   number_of_native_contexts: number;
 *   number_of_detached_contexts: number;
 *   }}
 */
function getHeapStatistics() {
  const buffer = heapStatisticsBuffer;

  updateHeapStatisticsBuffer();

  return {
    total_heap_size: buffer[kTotalHeapSizeIndex],
    total_heap_size_executable: buffer[kTotalHeapSizeExecutableIndex],
    total_physical_size: buffer[kTotalPhysicalSizeIndex],
    total_available_size: buffer[kTotalAvailableSize],
    used_heap_size: buffer[kUsedHeapSizeIndex],
    heap_size_limit: buffer[kHeapSizeLimitIndex],
    malloced_memory: buffer[kMallocedMemoryIndex],
    peak_malloced_memory: buffer[kPeakMallocedMemoryIndex],
    does_zap_garbage: buffer[kDoesZapGarbageIndex],
    number_of_native_contexts: buffer[kNumberOfNativeContextsIndex],
    number_of_detached_contexts: buffer[kNumberOfDetachedContextsIndex],
    total_global_handles_size: buffer[kTotalGlobalHandlesSizeIndex],
    used_global_handles_size: buffer[kUsedGlobalHandlesSizeIndex],
    external_memory: buffer[kExternalMemoryIndex],
    total_allocated_bytes: buffer[kTotalAllocatedBytes],
  };
}

/**
 * Gets the current V8 heap space statistics.
 * @returns {{
 *   space_name: string;
 *   space_size: number;
 *   space_used_size: number;
 *   space_available_size: number;
 *   physical_space_size: number;
 *   }[]}
 */
function getHeapSpaceStatistics() {
  const heapSpaceStatistics = new Array(kNumberOfHeapSpaces);
  const buffer = heapSpaceStatisticsBuffer;

  for (let i = 0; i < kNumberOfHeapSpaces; i++) {
    updateHeapSpaceStatisticsBuffer(i);
    heapSpaceStatistics[i] = {
      space_name: kHeapSpaces[i],
      space_size: buffer[kSpaceSizeIndex],
      space_used_size: buffer[kSpaceUsedSizeIndex],
      space_available_size: buffer[kSpaceAvailableSizeIndex],
      physical_space_size: buffer[kPhysicalSpaceSizeIndex],
    };
  }

  return heapSpaceStatistics;
}

/**
 * Gets the current V8 heap code statistics.
 * @returns {{
 *   code_and_metadata_size: number;
 *   bytecode_and_metadata_size: number;
 *   external_script_source_size: number;
 *   cpu_profiler_metadata_size: number;
 *   }}
 */
function getHeapCodeStatistics() {
  const buffer = heapCodeStatisticsBuffer;

  updateHeapCodeStatisticsBuffer();
  return {
    code_and_metadata_size: buffer[kCodeAndMetadataSizeIndex],
    bytecode_and_metadata_size: buffer[kBytecodeAndMetadataSizeIndex],
    external_script_source_size: buffer[kExternalScriptSourceSizeIndex],
    cpu_profiler_metadata_size: buffer[kCPUProfilerMetaDataSizeIndex],
  };
}

let heapSnapshotNearHeapLimitCallbackAdded = false;
function setHeapSnapshotNearHeapLimit(limit) {
  validateUint32(limit, 'limit', true);
  if (heapSnapshotNearHeapLimitCallbackAdded ||
      getOptionValue('--heapsnapshot-near-heap-limit') > 0
  ) {
    return;
  }
  heapSnapshotNearHeapLimitCallbackAdded = true;
  _setHeapSnapshotNearHeapLimit(limit);
}

let heapProfileNearHeapLimitAdded = false;
function setHeapProfileNearHeapLimit(limit) {
  validateUint32(limit, 'limit', true);
  if (heapProfileNearHeapLimitAdded) {
    return;
  }
  _setHeapProfileNearHeapLimit(limit);
  heapProfileNearHeapLimitAdded = true;
}

const detailLevelDict = {
  __proto__: null,
  detailed: detailLevel.DETAILED,
  brief: detailLevel.BRIEF,
};

function getCppHeapStatistics(type = 'detailed') {
  validateOneOf(type, 'type', ['brief', 'detailed']);
  const result = _getCppHeapStatistics(detailLevelDict[type]);
  result.detail_level = type;
  return result;
}

/* V8 serialization API */

/* JS methods for the base objects */
Serializer.prototype._getDataCloneError = Error;

/**
 * Reads raw bytes from the deserializer's internal buffer.
 * @param {number} length
 * @returns {Buffer}
 */
Deserializer.prototype.readRawBytes = function readRawBytes(length) {
  const offset = this._readRawBytes(length);
  // `this.buffer` can be a Buffer or a plain Uint8Array, so just calling
  // `.slice()` doesn't work.
  return new FastBuffer(this.buffer.buffer,
                        this.buffer.byteOffset + offset,
                        length);
};

// High bit: a V8-encoded ArrayBuffer replaces length + raw bytes.
const kNestedArrayBufferFlag = 0x80000000;
const kTypeIndexMask = 0x7fffffff;

// sliceToImmutable() is not a primordial and can be replaced before this
// module loads, so only views over a whole buffer are nested.
function immutableRange(serializer, buffer, byteOffset, byteLength) {
  if (byteOffset === 0 &&
      ArrayBufferPrototypeGetByteLength(buffer) === byteLength) {
    return buffer;
  }
  throw new serializer._getDataCloneError(
    'Cannot serialize a view over part of an immutable ArrayBuffer. ' +
    'Serialize a view over buffer.sliceToImmutable(start, end) instead');
}

function arrayBufferViewTypeToIndex(abView) {
  const type = ObjectPrototypeToString(abView);
  if (type === '[object Int8Array]') return 0;
  if (type === '[object Uint8Array]') return 1;
  if (type === '[object Uint8ClampedArray]') return 2;
  if (type === '[object Int16Array]') return 3;
  if (type === '[object Uint16Array]') return 4;
  if (type === '[object Int32Array]') return 5;
  if (type === '[object Uint32Array]') return 6;
  if (type === '[object Float32Array]') return 7;
  if (type === '[object Float64Array]') return 8;
  if (type === '[object DataView]') return 9;
  // Index 10 is FastBuffer.
  if (type === '[object BigInt64Array]') return 11;
  if (type === '[object BigUint64Array]') return 12;
  if (type === '[object Float16Array]') return 13;
  return -1;
}

function arrayBufferViewIndexToType(index) {
  if (index === 0) return Int8Array;
  if (index === 1) return Uint8Array;
  if (index === 2) return Uint8ClampedArray;
  if (index === 3) return Int16Array;
  if (index === 4) return Uint16Array;
  if (index === 5) return Int32Array;
  if (index === 6) return Uint32Array;
  if (index === 7) return Float32Array;
  if (index === 8) return Float64Array;
  if (index === 9) return DataView;
  if (index === 10) return FastBuffer;
  if (index === 11) return BigInt64Array;
  if (index === 12) return BigUint64Array;
  if (index === 13) return Float16Array;
  return undefined;
}

const kX509CertificateHostObject = 14;
const kDOMExceptionHostObject = 15;
let x509Serialization;

function getX509Serialization() {
  x509Serialization ??= require('internal/crypto/x509');
  return x509Serialization;
}

class DefaultSerializer extends Serializer {
  constructor() {
    super();

    this._setTreatArrayBufferViewsAsHostObjects(true);
    setTreatDOMExceptionsAsHostObjects(this);
  }

  /**
   * Used to write some kind of host object, i.e. an
   * object that is created by native C++ bindings.
   * @param {object} abView
   * @returns {void}
   */
  _writeHostObject(abView) {
    // Keep track of how to handle different ArrayBufferViews. The default
    // Serializer for Node does not use the V8 methods for serializing those
    // objects because Node's `Buffer` objects use pooled allocation in many
    // cases, and their underlying `ArrayBuffer`s would show up in the
    // serialization. Because a) those may contain sensitive data and the user
    // may not be aware of that and b) they are often much larger than the
    // `Buffer` itself, custom serialization is applied.
    if (isNativeError(abView)) {
      this.writeUint32(kDOMExceptionHostObject);
      this.writeValue(abView[messaging_clone_symbol]().data);
      return;
    }
    if (!ArrayBufferIsView(abView) && hasOpenSSL) {
      const {
        getX509CertificateSnapshot,
        isX509Certificate,
      } = getX509Serialization();
      if (isX509Certificate(abView)) {
        const snapshot = getX509CertificateSnapshot(abView);
        this.writeUint32(kX509CertificateHostObject);
        this.writeUint32(snapshot.length);
        for (let j = 0; j < snapshot.length; j++) {
          this.writeUint32(snapshot[j].byteLength);
          this.writeRawBytes(snapshot[j]);
        }
        return;
      }
    }

    let i = 10;  // FastBuffer
    if (abView.constructor !== Buffer) {
      i = arrayBufferViewTypeToIndex(abView);
      if (i === -1) {
        throw new this._getDataCloneError(
          `Unserializable host object: ${inspect(abView)}`);
      }
    }
    const { buffer, byteOffset, byteLength } = abView;
    if (isImmutableArrayBuffer(buffer)) {
      this.writeUint32(i | kNestedArrayBufferFlag);
      this.writeValue(immutableRange(this, buffer, byteOffset, byteLength));
      return;
    }
    this.writeUint32(i);
    this.writeUint32(byteLength);
    this.writeRawBytes(new Uint8Array(buffer, byteOffset, byteLength));
  }
}

class DefaultDeserializer extends Deserializer {
  /**
   * Used to read some kind of host object, i.e. an
   * object that is created by native C++ bindings.
   * @returns {any}
   */
  _readHostObject() {
    const typeIndex = this.readUint32();
    if (typeIndex === kDOMExceptionHostObject) {
      const data = this.readValue();
      const { DOMException, QuotaExceededError } = internalBinding('messaging');
      const instance = 'quota' in data ?
        new QuotaExceededError() : new DOMException();
      instance[messaging_deserialize_symbol](data);
      return instance;
    }
    if (typeIndex === kX509CertificateHostObject) {
      const count = this.readUint32();
      if (!hasOpenSSL || count === 0) {
        throw new ERR_INVALID_STATE('Invalid serialized X509Certificate');
      }
      const snapshot = new Array(count);
      for (let i = 0; i < count; i++) {
        const byteLength = this.readUint32();
        ObjectDefineProperty(snapshot, i, {
          __proto__: null,
          configurable: true,
          enumerable: true,
          value: this.readRawBytes(byteLength),
          writable: true,
        });
      }
      const { createX509CertificateFromSnapshot } = getX509Serialization();
      return createX509CertificateFromSnapshot(snapshot);
    }
    const ctor = arrayBufferViewIndexToType(typeIndex & kTypeIndexMask);
    if (ctor === undefined) {
      throw new ERR_INVALID_STATE(
        `unknown ArrayBufferView type index ${typeIndex}`);
    }
    const BYTES_PER_ELEMENT = ctor.BYTES_PER_ELEMENT || 1;

    if ((typeIndex & kNestedArrayBufferFlag) !== 0) {
      const buffer = this.readValue();
      if (!isArrayBuffer(buffer)) {
        throw new ERR_INVALID_STATE(
          'expected an ArrayBuffer value for an ArrayBufferView');
      }
      const bufferLength = ArrayBufferPrototypeGetByteLength(buffer);
      if (bufferLength % BYTES_PER_ELEMENT !== 0) {
        throw new ERR_INVALID_STATE(
          `${bufferLength} bytes do not fit ${ctor.name}`);
      }
      return new ctor(buffer, 0, bufferLength / BYTES_PER_ELEMENT);
    }

    const byteLength = this.readUint32();
    const byteOffset = this._readRawBytes(byteLength);

    const offset = this.buffer.byteOffset + byteOffset;
    if (offset % BYTES_PER_ELEMENT === 0 &&
        !isImmutableArrayBuffer(this.buffer.buffer)) {
      return new ctor(this.buffer.buffer,
                      offset,
                      byteLength / BYTES_PER_ELEMENT);
    }
    // Copy to an aligned, mutable buffer first.
    const buffer_copy = Buffer.allocUnsafe(byteLength);
    TypedArrayPrototypeSet(buffer_copy,
                           new Uint8Array(this.buffer.buffer, offset, byteLength));
    return new ctor(buffer_copy.buffer,
                    buffer_copy.byteOffset,
                    byteLength / BYTES_PER_ELEMENT);
  }
}

/**
 * Uses a `DefaultSerializer` to serialize `value`
 * into a buffer.
 * @param {any} value
 * @returns {Buffer}
 */
function serialize(value) {
  const ser = new DefaultSerializer();
  ser.writeHeader();
  ser.writeValue(value);
  return ser.releaseBuffer();
}

/**
 * Uses a `DefaultDeserializer` with default options
 * to read a JavaScript value from a buffer.
 * @param {Buffer | TypedArray | DataView} buffer
 * @returns {any}
 */
function deserialize(buffer) {
  const der = new DefaultDeserializer(buffer);
  der.readHeader();
  return der.readValue();
}

class GCProfiler {
  #profiler = null;

  start() {
    if (!this.#profiler) {
      this.#profiler = new binding.GCProfiler();
      this.#profiler.start();
    }
  }

  stop() {
    if (this.#profiler) {
      const data = this.#profiler.stop();
      this.#profiler = null;
      return JSONParse(data);
    }
  }

  [SymbolDispose]() {
    this.stop();
  }
}

module.exports = {
  cachedDataVersionTag,
  getHeapSnapshot,
  getHeapStatistics,
  getHeapSpaceStatistics,
  getHeapCodeStatistics,
  getCppHeapStatistics,
  setFlagsFromString,
  Serializer,
  Deserializer,
  DefaultSerializer,
  DefaultDeserializer,
  deserialize,
  takeCoverage: profiler.takeCoverage,
  stopCoverage: profiler.stopCoverage,
  serialize,
  writeHeapSnapshot,
  promiseHooks,
  queryObjects,
  startupSnapshot,
  setHeapSnapshotNearHeapLimit,
  setHeapProfileNearHeapLimit,
  GCProfiler,
  isStringOneByteRepresentation,
  startCpuProfile,
  startHeapProfile,
};
