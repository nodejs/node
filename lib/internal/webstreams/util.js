'use strict';

const {
  Array,
  ArrayBufferPrototypeGetByteLength,
  ArrayBufferPrototypeGetDetached,
  ArrayBufferPrototypeSlice,
  DataViewPrototypeGetBuffer,
  DataViewPrototypeGetByteLength,
  DataViewPrototypeGetByteOffset,
  FunctionPrototypeCall,
  MathMax,
  NumberIsNaN,
  ObjectDefineProperty,
  ObjectFreeze,
  Promise,
  PromisePrototypeThen,
  PromiseReject,
  PromiseResolve,
  Symbol,
  TypedArrayPrototypeGetBuffer,
  TypedArrayPrototypeGetByteLength,
  TypedArrayPrototypeGetByteOffset,
  TypedArrayPrototypeGetSymbolToStringTag,
  Uint8Array,
} = primordials;

const {
  codes: {
    ERR_INVALID_ARG_VALUE,
  },
} = require('internal/errors');

const {
  copyArrayBuffer,
} = internalBinding('buffer');

const {
  inspect,
} = require('util');

const {
  constants: {
    kPending,
  },
  getPromiseDetails,
} = internalBinding('util');

const assert = require('internal/assert');

const {
  validateFunction,
} = require('internal/validators');

const kState = Symbol('kState');
const kType = Symbol('kType');

const getNonWritablePropertyDescriptor = (value) => {
  return {
    __proto__: null,
    configurable: true,
    value,
  };
};

function extractHighWaterMark(value, defaultHWM) {
  if (value === undefined) return defaultHWM;
  const coercedValue = +value;
  if (NumberIsNaN(coercedValue) ||
      coercedValue < 0)
    throw new ERR_INVALID_ARG_VALUE.RangeError('strategy.highWaterMark', value);
  return coercedValue;
}

// The default size algorithm is never exposed to user code, so a single
// shared function avoids one closure allocation per stream.
const defaultSizeAlgorithm = () => 1;

const sizeNameDescriptor = { __proto__: null, value: 'size' };
const byteSizeFunction = ObjectDefineProperty(
  (chunk) => chunk.byteLength,
  'name',
  sizeNameDescriptor,
);
const countSizeFunction = ObjectDefineProperty(
  () => 1,
  'name',
  sizeNameDescriptor,
);

function extractSizeAlgorithm(size) {
  if (size === undefined || size === countSizeFunction)
    return defaultSizeAlgorithm;
  validateFunction(size, 'strategy.size');
  return size;
}

// Invoke a QueuingStrategySize callback and coerce its return value to
// an unrestricted double, per Web IDL.
function callSizeAlgorithm(sizeAlgorithm, chunk) {
  return +(sizeAlgorithm === byteSizeFunction ?
    chunk.byteLength :
    FunctionPrototypeCall(sizeAlgorithm, undefined, chunk));
}

function customInspect(depth, options, name, data) {
  if (depth < 0)
    return this;

  const opts = {
    ...options,
    depth: options.depth == null ? null : options.depth - 1,
  };

  return `${name} ${inspect(data, opts)}`;
}

// These use the original prototype getters so that user tampering with
// the buffer, byteLength, and byteOffset properties on ArrayBuffer and
// ArrayBufferView's is not observed. They run once or more per chunk on
// every byte-stream path, so they must not go through a reflective get
// (the previous view.constructor.prototype lookup was both slower and
// spoofable via a user-defined .constructor).

function ArrayBufferViewGetBuffer(view) {
  return TypedArrayPrototypeGetSymbolToStringTag(view) !== undefined ?
    TypedArrayPrototypeGetBuffer(view) :
    DataViewPrototypeGetBuffer(view);
}

function ArrayBufferViewGetByteLength(view) {
  return TypedArrayPrototypeGetSymbolToStringTag(view) !== undefined ?
    TypedArrayPrototypeGetByteLength(view) :
    DataViewPrototypeGetByteLength(view);
}

function ArrayBufferViewGetByteOffset(view) {
  return TypedArrayPrototypeGetSymbolToStringTag(view) !== undefined ?
    TypedArrayPrototypeGetByteOffset(view) :
    DataViewPrototypeGetByteOffset(view);
}

function cloneAsUint8Array(view) {
  let buffer;
  let byteOffset;
  let byteLength;
  if (TypedArrayPrototypeGetSymbolToStringTag(view) !== undefined) {
    buffer = TypedArrayPrototypeGetBuffer(view);
    byteOffset = TypedArrayPrototypeGetByteOffset(view);
    byteLength = TypedArrayPrototypeGetByteLength(view);
  } else {
    buffer = DataViewPrototypeGetBuffer(view);
    byteOffset = DataViewPrototypeGetByteOffset(view);
    byteLength = DataViewPrototypeGetByteLength(view);
  }
  return new Uint8Array(
    ArrayBufferPrototypeSlice(buffer, byteOffset, byteOffset + byteLength),
  );
}

// True when `value` cannot be a thenable: null, undefined, or a
// non-object non-function primitive. Objects and functions are treated
// as maybe-thenable without looking up `.then` (that lookup is
// observable). Proxies of objects/functions take the maybe-thenable
// path; a Proxy around a primitive is still an object.
function isNonThenable(value) {
  return value === null ||
    (typeof value !== 'object' && typeof value !== 'function');
}

function canCopyArrayBuffer(toBuffer, toIndex, fromBuffer, fromIndex, count) {
  return toBuffer !== fromBuffer &&
    !ArrayBufferPrototypeGetDetached(toBuffer) &&
    !ArrayBufferPrototypeGetDetached(fromBuffer) &&
    toIndex + count <= ArrayBufferPrototypeGetByteLength(toBuffer) &&
    fromIndex + count <= ArrayBufferPrototypeGetByteLength(fromBuffer);
}

// Backing store for the spec's [[queue]]: a power-of-two ring buffer
// instead of a plain array. Entries are pushed at the tail and consumed
// at the head, so a plain array either moves every element or forces the
// engine to re-linearize on each shift, and the default controllers would
// additionally have to allocate a { value, size } wrapper object per
// chunk just to keep the pair together. Default readable/writable
// controller queues store each entry as (value, size) in two consecutive
// slots via the *Pair methods; the readable byte controller queue stores
// (buffer, byteOffset, byteLength) in four-slot stride via the
// *ByteChunk methods; request queues store single slots via
// push/shift/peek. A given instance only ever uses one access pattern,
// so head/tail stay aligned to the entry stride.
class Queue {
  constructor(listLength = 8) {
    this.head = 0;
    this.tail = 0;
    // Number of logical entries currently in the queue.
    this.length = 0;
    this.capacityMask = listLength - 1;
    this.list = new Array(listLength);
    this.dequeuedSize = 0;
    this.dequeuedByteOffset = 0;
    this.dequeuedByteLength = 0;
  }

  // Single-slot entries (read/write request and pendingPullInto queues).

  push(entry) {
    if (this.length === this.list.length)
      this.grow();
    const tail = this.tail;
    this.list[tail] = entry;
    this.tail = (tail + 1) & this.capacityMask;
    this.length++;
  }

  shift() {
    const head = this.head;
    const list = this.list;
    const entry = list[head];
    list[head] = undefined;
    if (--this.length === 0) {
      this.head = 0;
      this.tail = 0;
      if (list.length > 1024) {
        list.length = 8;
        this.capacityMask = 0b111;
      }
    } else {
      this.head = (head + 1) & this.capacityMask;
    }
    return entry;
  }

  peek() {
    return this.list[this.head];
  }

  // Two-slot (value, size) entries (default controller queues). The
  // stride is always 2 and capacities are even, so `tail + 1`/`head + 1`
  // never need to wrap.

  pushPair(value, size) {
    if (this.length * 2 === this.list.length)
      this.grow();
    const tail = this.tail;
    const list = this.list;
    list[tail] = value;
    list[tail + 1] = size;
    this.tail = (tail + 2) & this.capacityMask;
    this.length++;
  }

  // Returns the dequeued value; the size of the same entry is left in
  // `this.dequeuedSize` so that callers can update [[queueTotalSize]]
  // without a per-entry wrapper object having to exist.
  shiftPair() {
    const head = this.head;
    const list = this.list;
    const value = list[head];
    this.dequeuedSize = list[head + 1];
    list[head] = undefined;
    list[head + 1] = undefined;
    if (--this.length === 0) {
      this.head = 0;
      this.tail = 0;
      if (list.length > 1024) {
        list.length = 8;
        this.capacityMask = 0b111;
      }
    } else {
      this.head = (head + 2) & this.capacityMask;
    }
    return value;
  }

  peekPairValue() {
    return this.list[this.head];
  }

  // Four-slot (buffer, byteOffset, byteLength, unused) entries for
  // ReadableByteStreamController queues, avoiding a per-chunk descriptor
  // object allocation. Stride 4 divides every power-of-two capacity >= 8,
  // so `tail + 1`/`tail + 2` never wrap.

  pushByteChunk(buffer, byteOffset, byteLength) {
    if (this.length * 4 === this.list.length)
      this.grow();
    const tail = this.tail;
    const list = this.list;
    list[tail] = buffer;
    list[tail + 1] = byteOffset;
    list[tail + 2] = byteLength;
    this.tail = (tail + 4) & this.capacityMask;
    this.length++;
  }

  shiftByteChunk() {
    const head = this.head;
    const list = this.list;
    const buffer = list[head];
    this.dequeuedByteOffset = list[head + 1];
    this.dequeuedByteLength = list[head + 2];
    list[head] = undefined;
    list[head + 1] = undefined;
    list[head + 2] = undefined;
    if (--this.length === 0) {
      this.head = 0;
      this.tail = 0;
      if (list.length > 1024) {
        list.length = 8;
        this.capacityMask = 0b111;
      }
    } else {
      this.head = (head + 4) & this.capacityMask;
    }
    return buffer;
  }

  // The ring is completely full (the tail has caught up with the head, so
  // the next push would overwrite the oldest entry): double the capacity,
  // re-linearizing from the head so index arithmetic stays trivial.
  // Growing before the push rather than after it lets the initial 8-slot
  // ring hold four (value, size) pairs without reallocating.
  grow() {
    const list = this.list;
    const capacity = list.length;
    const head = this.head;
    if (head !== 0) {
      const relinearized = new Array(capacity * 2);
      let n = 0;
      for (let i = head; i < capacity; i++)
        relinearized[n++] = list[i];
      for (let i = 0; i < head; i++)
        relinearized[n++] = list[i];
      this.list = relinearized;
      this.head = 0;
    } else {
      list.length = capacity * 2;
    }
    this.tail = capacity;
    this.capacityMask = (capacity * 2) - 1;
  }
}

// Controllers start out with (and are reset to) this shared immutable
// empty queue, so constructing a stream never allocates queue storage;
// a real Queue is materialized by the enqueue paths on first use. All
// dequeue/peek paths are guarded by `.length` (or the equivalent
// [[queueTotalSize]]) checks, so they can never observe the sentinel in
// a mutating way; it never stores entries, so it gets a zero-length
// backing list.
const kEmptyQueue = ObjectFreeze(new Queue(0));

function materializeQueue(state) {
  const queue = state.queue;
  if (queue === kEmptyQueue)
    return state.queue = new Queue();
  return queue;
}

// The queue helpers below run once per chunk on the hot paths of every
// default readable/writable stream, so they load the controller state a
// single time and don't assert the existence of the queue fields (both
// are unconditionally initialized during controller setup and only ever
// replaced wholesale).
function dequeueValue(controller) {
  const state = controller[kState];
  const queue = state.queue;
  assert(queue.length);
  const value = queue.shiftPair();
  state.queueTotalSize = MathMax(0, state.queueTotalSize - queue.dequeuedSize);
  return value;
}

function resetQueue(controller) {
  const state = controller[kState];
  state.queue = kEmptyQueue;
  state.queueTotalSize = 0;
}

function peekQueueValue(controller) {
  const state = controller[kState];
  assert(state.queue.length);
  return state.queue.peekPairValue();
}

function enqueueValueWithSize(controller, value, size) {
  const state = controller[kState];
  assert(typeof size === 'number');
  if (NumberIsNaN(size) ||
      size < 0 ||
      size === Infinity) {
    throw new ERR_INVALID_ARG_VALUE.RangeError('size', size);
  }
  materializeQueue(state).pushPair(value, size);
  state.queueTotalSize += size;
}

// The user-provided methods of a source, sink, or transformer are stored
// directly in controller state next to their owning object and invoked
// with FunctionPrototypeCall() instead of allocating per-stream wrapper
// closures. The one-shot methods (close, abort, flush, cancel) are called
// the way the reference implementation's promiseCall() does: a synchronous
// throw becomes a rejection and the result is adopted through a fresh
// promise, so a returned promise settles the caller two microtasks later
// and a plain value settles it at once.
function promiseCall1Param(fn, thisArg, arg) {
  let result;
  try {
    result = FunctionPrototypeCall(fn, thisArg, arg);
  } catch (error) {
    return PromiseReject(error);
  }
  return promiseResolvedWith(result);
}

function promiseCallNoParams(fn, thisArg) {
  let result;
  try {
    result = FunctionPrototypeCall(fn, thisArg);
  } catch (error) {
    return PromiseReject(error);
  }
  return promiseResolvedWith(result);
}

function promiseResolvedWith(value) {
  if (value === null ||
      (typeof value !== 'object' && typeof value !== 'function')) {
    return PromiseResolve(value);
  }
  return new Promise((resolve) => resolve(value));
}

// A single shared, forever-resolved promise used to enqueue a reaction at
// the next microtask checkpoint without allocating a fresh promise.
const kResolvedPromise = PromiseResolve();

// Returned by an internal algorithm to signal that it parked the
// operation and takes responsibility for delivering the fulfilled (or
// rejected) continuation itself later, instead of settling a promise
// (see the transform stream source pull algorithm).
const kParkedAlgorithmResult = Symbol('kParkedAlgorithmResult');

// Start algorithm of internal streams whose creator delivers the
// post-start step itself (see transformStreamStart): the controller setup
// leaves `started` unset when the start result is this sentinel.
const kDeferredStart = Symbol('kDeferredStart');

function deferredStartAlgorithm() {
  return kDeferredStart;
}

// Wires the (possibly non-thenable) result of an underlying algorithm
// callback to its fulfilled/rejected continuations. A non-thenable result
// means fulfillment is guaranteed and no then() lookup is observable, so
// the fulfillment step is enqueued directly at the exact microtask
// position the coerced promise's reaction would have had, skipping the
// per-chunk promise allocation. For thenable results PromiseResolve()
// matches the spec's "a promise resolved with" conversion (identity for
// native promises).
function thenAlgorithmResult(result, onFulfilled, onRejected) {
  if (result === undefined) {
    PromisePrototypeThen(kResolvedPromise, onFulfilled);
    return;
  }
  if (result === kParkedAlgorithmResult)
    return;
  if (isNonThenable(result)) {
    PromisePrototypeThen(kResolvedPromise, onFulfilled);
  } else {
    PromisePrototypeThen(PromiseResolve(result), onFulfilled, onRejected);
  }
}

function isPromisePending(promise) {
  if (promise === undefined) return false;
  const details = getPromiseDetails(promise);
  return details?.[0] === kPending;
}

// Shared shapes for lazily-materialized { promise, resolve, reject }
// records whose settlement is already known.
function resolvedRecord() {
  return {
    promise: PromiseResolve(),
    resolve: undefined,
    reject: undefined,
  };
}

function rejectedHandledRecord(error) {
  const record = {
    promise: PromiseReject(error),
    resolve: undefined,
    reject: undefined,
  };
  setPromiseHandled(record.promise);
  return record;
}

// A single shared, forever-pending promise carried by the duck-typed
// promise records that pipeTo and tee install on their internal reader
// and writer (see ClosedPromiseHook in readablestream.js): the probes on
// the erroring/release paths see a pending promise, and setPromiseHandled
// skips it so that no reaction ever accumulates on it.
const kPendingPromise = new Promise(() => {});

function setPromiseHandled(promise) {
  if (promise === kPendingPromise)
    return;
  // Alternatively, we could use the native API
  // MarkAsHandled, but this avoids the extra boundary cross
  // and is hopefully faster at the cost of an extra Promise
  // allocation.
  PromisePrototypeThen(promise, undefined, () => {});
}

// Shared non-op for missing start/pull/write/cancel/close/abort/flush
// algorithm callbacks: the non-thenable return takes the allocation-free
// fast path in thenAlgorithmResult() and settles promiseCall*() at once.
function nonOpCallback() {}

let transfer;
function lazyTransfer() {
  if (transfer === undefined)
    transfer = require('internal/webstreams/transfer');
  return transfer;
}

module.exports = {
  ArrayBufferViewGetBuffer,
  ArrayBufferViewGetByteLength,
  ArrayBufferViewGetByteOffset,
  Queue,
  byteSizeFunction,
  callSizeAlgorithm,
  canCopyArrayBuffer,
  cloneAsUint8Array,
  copyArrayBuffer,
  countSizeFunction,
  customInspect,
  defaultSizeAlgorithm,
  deferredStartAlgorithm,
  dequeueValue,
  enqueueValueWithSize,
  extractHighWaterMark,
  extractSizeAlgorithm,
  getNonWritablePropertyDescriptor,
  isNonThenable,
  isPromisePending,
  kDeferredStart,
  kEmptyQueue,
  kParkedAlgorithmResult,
  kPendingPromise,
  kResolvedPromise,
  kState,
  kType,
  lazyTransfer,
  materializeQueue,
  nonOpCallback,
  peekQueueValue,
  promiseCall1Param,
  promiseCallNoParams,
  rejectedHandledRecord,
  resetQueue,
  resolvedRecord,
  setPromiseHandled,
  thenAlgorithmResult,
};
