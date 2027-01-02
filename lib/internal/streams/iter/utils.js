'use strict';

const {
  Array,
  ArrayBufferPrototypeGetByteLength,
  ArrayBufferPrototypeGetDetached,
  ArrayBufferPrototypeGetResizable,
  ArrayPrototypeSlice,
  DataViewPrototypeGetBuffer,
  DataViewPrototypeGetByteLength,
  DataViewPrototypeGetByteOffset,
  FunctionPrototypeCall,
  ObjectDefineProperty,
  ObjectFreeze,
  ObjectSetPrototypeOf,
  Promise,
  PromisePrototypeThen,
  PromiseReject,
  PromiseResolve,
  PromiseWithResolvers,
  SafeWeakSet,
  SymbolAsyncIterator,
  TypedArrayPrototypeGetBuffer,
  TypedArrayPrototypeGetByteLength,
  TypedArrayPrototypeGetByteOffset,
  TypedArrayPrototypeSet,
  Uint8Array,
} = primordials;

const {
  addAbortAlgorithm,
  getAbortReason,
  isAborted,
  removeAbortAlgorithm,
  throwIfAborted,
} = require('internal/util');

const {
  arrayBufferViewHasBuffer,
  markPromiseAsHandled,
} = internalBinding('util');

const { TextEncoder } = require('internal/encoding');
const { markAsUntransferable } = require('internal/buffer');
const { utf8WriteStatic } = internalBinding('buffer');
const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_STATE,
  },
} = require('internal/errors');

const {
  isAnyArrayBuffer,
  isSharedArrayBuffer,
  isTypedArray,
  isUint8Array,
} = require('internal/util/types');
const {
  AbortController,
  abortSignal,
  getControllerSignal,
} = require('internal/abort_controller');
const { RingBuffer } = require('internal/streams/iter/ringbuffer');

const {
  validateInteger,
  validateOneOf,
} = require('internal/validators');
const {
  converters,
} = require('internal/streams/iter/webidl');
const {
  kValidatedTransform,
} = require('internal/streams/iter/types');

// Shared `addEventListener()` options for one-time 'abort' listeners. Frozen
// because signals can come from user code, and a patched addEventListener()
// must not be able to change the options for every later registration.

// Cached resolved promise to avoid allocating a new one on every sync fast-path.
const kResolvedPromise = PromiseResolve();

// A pending promise and its resolving functions, for paths that create one
// per read or per batch. PromiseWithResolvers() also allocates an object to
// return the three in (about 85 of its 300 bytes without pointer
// compression). The executor runs synchronously, so the functions are taken
// from these slots right after the promise is created:
//   const promise = newPendingPromise();
//   const resolve = takeResolve();
//   const reject = takeReject();
let capturedResolve;
let capturedReject;
function captureResolvers(resolve, reject) {
  capturedResolve = resolve;
  capturedReject = reject;
}

function newPendingPromise() {
  return new Promise(captureResolvers);
}

function takeResolve() {
  const resolve = capturedResolve;
  capturedResolve = undefined;
  return resolve;
}

function takeReject() {
  const reject = capturedReject;
  capturedReject = undefined;
  return reject;
}

// The same, for a promise that is only ever resolved: only takeResolve()
// follows it.
function captureResolve(resolve) {
  capturedResolve = resolve;
}

function newResolveOnlyPromise() {
  return new Promise(captureResolve);
}

// Shared TextEncoder instance for string conversion.
const encoder = new TextEncoder();

// Small strings are encoded into a pool, like Buffer.from(string), instead
// of each into an ArrayBuffer of its own: writing many small strings, as a
// server-side renderer does, is otherwise mostly the cost of allocating
// them. The pool is untransferable, so that transferring the buffer of one
// chunk cannot detach the others. A string is pooled when its UTF-8 encoding
// fits in kMaxPooledByteLength bytes for certain: every UTF-16 code unit
// encodes to at most 3 bytes.
const kStringPoolSize = 64 * 1024;
const kMaxPooledLength = 8 * 1024 / 3;
let stringPool = null;
let stringPoolBuffer;
let stringPoolOffset = 0;

function encodeString(string) {
  const length = string.length;
  if (length > kMaxPooledLength) return encoder.encode(string);
  const maxByteLength = length * 3;
  if (stringPool === null ||
      maxByteLength > kStringPoolSize - stringPoolOffset) {
    stringPool = new Uint8Array(kStringPoolSize);
    stringPoolBuffer = TypedArrayPrototypeGetBuffer(stringPool);
    markAsUntransferable(stringPoolBuffer);
    stringPoolOffset = 0;
  }
  const offset = stringPoolOffset;
  const written = utf8WriteStatic(stringPool, string, offset, maxByteLength);
  // Keep the chunks 8-byte aligned, as Buffer does.
  stringPoolOffset = (offset + written + 7) & ~7;
  return new Uint8Array(stringPoolBuffer, offset, written);
}

// Default high water marks for push and multi-consumer streams. These values
// are somewhat arbitrary but have been tested across various workloads and
// appear to yield the best overall throughput/latency balance.

/** Minimum and default byte budget for push streams (single-consumer). */
const kPushDefaultBudget = 16384;

/** Default byte budget for broadcast and share streams (multi-consumer). */
const kMultiConsumerDefaultBudget = 65536;

/**
 * Iterator result object (`{ done, value }`) for the iterators returned by
 * this module. A result is created for every chunk, so it must be cheap.
 *
 * `new IterResult(done, value)` literals are created in V8 dictionary
 * mode, which costs several times more than an ordinary object. Instances
 * of this constructor have fast properties, always with the same shape
 * (`done` before `value`), and still have no %Object.prototype% in their
 * prototype chain, so a polluted `Object.prototype.then` cannot turn a
 * result into a thenable when an async `next()` resolves with it. The
 * prototype is a single empty, frozen, null-prototype object (V8 gives
 * objects fast properties once they are used as a prototype).
 * @param {boolean} done
 * @param {any} value
 */
function IterResult(done, value) {
  this.done = done;
  this.value = value;
}
// The non-enumerable `constructor` lets util.inspect() print results as
// `IterResult { done, value }`.
IterResult.prototype = ObjectFreeze(ObjectDefineProperty(
  { __proto__: null }, 'constructor', { __proto__: null, value: IterResult }));

/**
 * Register a handler for an AbortSignal, handling the already-aborted case.
 * If the signal is already aborted, calls handler immediately.
 * Otherwise, adds a one-time 'abort' listener.
 * @param {AbortSignal} signal
 * @param {Function} handler
 */
function onSignalAbort(signal, handler) {
  if (isAborted(signal)) {
    handler();
  } else {
    addAbortAlgorithm(signal, handler);
  }
}

/**
 * The async iterable returned for a signal that has already aborted (by
 * pull(), merge(), and the consumers of a broadcast or share): its iterators
 * reject every next() call with `reason` until return() or throw() is
 * called. return() then resolves with the end, throw() rejects with the
 * value passed to it, and later next() calls report the end.
 * @param {any} reason
 * @returns {AsyncIterable}
 */
function createAbortedIterable(reason) {
  return {
    __proto__: null,
    [SymbolAsyncIterator]() {
      let stopped = false;
      return ObjectSetPrototypeOf({
        next() {
          if (stopped) return PromiseResolve(new IterResult(true, undefined));
          return PromiseReject(reason);
        },
        return(value) {
          stopped = true;
          return PromiseResolve(new IterResult(true, value));
        },
        throw(error) {
          stopped = true;
          return PromiseReject(error);
        },
        [SymbolAsyncIterator]() {
          return this;
        },
      }, null);
    },
  };
}

/**
 * The abort state of a pipeline: what the AbortController of a pipeline in
 * the specification holds, without creating an AbortController unless its
 * signal is used. Most transforms never read the signal passed to them, so
 * most pipelines never need one. When the signal is first read, it is
 * created aborted with the same reason if the pipeline has been aborted:
 * nothing can have listened to it before, so this cannot be told apart from
 * a signal created with the pipeline. Code inside the pipeline checks
 * `aborted` instead of reading the signal.
 */
class PipelineAbort {
  aborted = false;
  reason = undefined;
  #controller = null;

  get signal() {
    let controller = this.#controller;
    if (controller === null) {
      controller = this.#controller = new AbortController();
      if (this.aborted) abortSignal(getControllerSignal(controller), this.reason);
    }
    return getControllerSignal(controller);
  }

  /**
   * Abort the pipeline with `reason`, if it is not aborted already. Abort
   * listeners on the signal, if it has been created, run synchronously, and
   * errors they throw propagate.
   * @param {any} reason
   */
  abort(reason) {
    if (this.aborted) return;
    this.aborted = true;
    this.reason = reason;
    if (this.#controller !== null) {
      abortSignal(getControllerSignal(this.#controller), reason);
    }
  }

  throwIfAborted() {
    if (this.aborted) throw this.reason;
  }
}

/**
 * Wait for `consume(iterator)`, which reads `iterator` (a normalized source)
 * to the end, unless `signal` aborts first. On an abort, `state.aborted` is
 * set, the source is closed without waiting, ignoring errors, and the
 * returned promise rejects with the abort reason at once, as a pull()
 * pipeline with `signal` would reject its pending pull; `consume` must check
 * `state.aborted` after each read and stop. Closing and rejecting wait for a
 * microtask, as the signal can abort while the source is called.
 *
 * This takes one listener and one promise for the whole read, instead of a
 * layer around the source adding a promise to every read.
 * @param {AsyncIterator} iterator
 * @param {AbortSignal} signal
 * @param {{ aborted: boolean }} state
 * @param {Function} consume
 * @returns {Promise<any>}
 */
function raceSignal(iterator, signal, state, consume) {
  const { promise, resolve, reject } = PromiseWithResolvers();
  let settled = false;
  function closeAndReject() {
    try {
      const returnMethod = iterator.return;
      if (typeof returnMethod === 'function') {
        markPromiseAsHandled(PromiseResolve(
          FunctionPrototypeCall(returnMethod, iterator)));
      }
    } catch {
      // The abort takes precedence over errors closing the source.
    }
    reject(getAbortReason(signal));
  }

  function onAbort() {
    if (settled) return;
    settled = true;
    state.aborted = true;
    PromisePrototypeThen(kResolvedPromise, closeAndReject);
  }
  // Added first, as the signal can abort while the source is read.
  addAbortAlgorithm(signal, onAbort);
  let consumed;
  try {
    consumed = consume(iterator);
  } catch (error) {
    consumed = PromiseReject(error);
  }
  PromisePrototypeThen(consumed, (value) => {
    if (settled) return;
    settled = true;
    removeAbortAlgorithm(signal, onAbort);
    resolve(value);
  }, (error) => {
    if (settled) return;
    settled = true;
    removeAbortAlgorithm(signal, onAbort);
    reject(error);
  });
  return promise;
}

/**
 * Wrap an async source so each pending read is abort-aware.
 * @param {AsyncIterable<Uint8Array[]>} source - The source to read from.
 * @param {AbortSignal|undefined} signal - Optional abort signal.
 * @returns {AsyncIterable<Uint8Array[]>}
 */
function yieldAbortable(source, signal) {
  if (signal === undefined) {
    return source;
  }

  return {
    __proto__: null,
    [SymbolAsyncIterator]() {
      return createAbortableIterator(source, signal);
    },
  };
}

/**
 * Iterator reading `source` until `signal` aborts, for yieldAbortable().
 *
 * This is what an async generator looping over the source with
 * abortableNext() would do, written out by hand: that costs an abort
 * listener, a promise race and an async generator layer for every value.
 * Instead, a single abort listener is added for the whole iteration, held
 * weakly so that the signal does not keep the iterator alive, and each
 * next() waits with a single promise that an abort rejects. As with the
 * generator:
 * - the source is opened by the first next(), unless the signal has aborted
 *   by then, and calls made while one is in progress are queued;
 * - an abort before or while reading a value, or once it has been read,
 *   rejects with the abort reason;
 * - unless the source has ended, an error (including an abort) closes it:
 *   if the signal is aborted, without waiting, otherwise waiting and
 *   rejecting with an error from closing it instead;
 * - return() closes the source, propagating errors from closing it.
 * @param {AsyncIterable} source
 * @param {AbortSignal} signal
 * @returns {AsyncIterator}
 */
function createAbortableIterator(source, signal) {
  let state = kStart;
  let iterator;
  let completed = false;
  // The settling functions of the pending next(), if any.
  let resolveNext = null;
  let rejectNext = null;
  const operations = createOperationQueue();

  const self = ObjectSetPrototypeOf({
    next() { return operations.run(doNext); },
    return(value) { return operations.run(doReturn, value); },
    throw(error) { return operations.run(doThrow, error); },
    [SymbolAsyncIterator]() { return this; },
  }, null);

  // The handle of the weakly held abort algorithm onAbort.
  let abortHandle;

  function onAbort() {
    if (rejectNext === null) return;
    const reject = rejectNext;
    resolveNext = rejectNext = null;
    fail(reject, getAbortReason(signal));
  }

  // What the generator did in its `catch` and `finally` blocks for `error`.
  function fail(reject, error) {
    state = kDone;
    removeAbortAlgorithm(signal, abortHandle);
    const aborted = isAborted(signal);
    if (!completed && typeof iterator.return === 'function') {
      let closed;
      try {
        const result = iterator.return();
        if (aborted) {
          // PromiseResolve(result) can reject if result is a thenable that
          // rejects, so mark it as handled even though the abort takes
          // precedence over the result of iterator.return().
          markPromiseAsHandled(PromiseResolve(result));
        } else {
          closed = PromiseResolve(result);
        }
      } catch (closeError) {
        operations.settled();
        reject(closeError);
        return;
      }
      if (closed !== undefined) {
        PromisePrototypeThen(closed, () => {
          operations.settled();
          reject(error);
        }, (closeError) => {
          operations.settled();
          reject(closeError);
        });
        return;
      }
    }
    operations.settled();
    reject(error);
  }

  function onResult(result) {
    if (resolveNext === null) return;  // Settled by an abort.
    const resolve = resolveNext;
    const reject = rejectNext;
    resolveNext = rejectNext = null;
    let done;
    let value;
    try {
      ({ done, value } = result);
      if (!done) throwIfAborted(signal);
    } catch (error) {
      fail(reject, error);
      return;
    }
    if (done) {
      completed = true;
      state = kDone;
      removeAbortAlgorithm(signal, abortHandle);
      operations.settled();
      resolve(new IterResult(true, undefined));
      return;
    }
    operations.settled();
    resolve(new IterResult(false, value));
  }

  function onError(error) {
    if (rejectNext === null) return;  // Settled by an abort.
    const reject = rejectNext;
    resolveNext = rejectNext = null;
    fail(reject, error);
  }

  function doNext() {
    if (state === kDone) {
      operations.settled();
      return PromiseResolve(new IterResult(true, undefined));
    }
    if (state === kStart) {
      // An abort before the first read ends the iteration without opening
      // the source.
      if (isAborted(signal)) {
        state = kDone;
        operations.settled();
        return PromiseReject(getAbortReason(signal));
      }
      try {
        iterator = source[SymbolAsyncIterator]();
      } catch (error) {
        state = kDone;
        operations.settled();
        return PromiseReject(error);
      }
      state = kActive;
      abortHandle = addAbortAlgorithm(signal, onAbort, self);
    }
    const promise = newPendingPromise();
    const resolve = takeResolve();
    const reject = takeReject();
    let next;
    try {
      throwIfAborted(signal);
      next = PromiseResolve(iterator.next());
    } catch (error) {
      fail(reject, error);
      return promise;
    }
    resolveNext = resolve;
    rejectNext = reject;
    PromisePrototypeThen(next, onResult, onError);
    // The signal can abort while iterator.next() runs.
    if (isAborted(signal)) onAbort();
    return promise;
  }

  function doReturn(value) {
    const result = new IterResult(true, value);
    if (state !== kActive) {
      state = kDone;
      operations.settled();
      return PromiseResolve(result);
    }
    state = kDone;
    removeAbortAlgorithm(signal, abortHandle);
    if (typeof iterator.return !== 'function') {
      operations.settled();
      return PromiseResolve(result);
    }
    let closed;
    try {
      closed = PromiseResolve(iterator.return());
    } catch (error) {
      operations.settled();
      return PromiseReject(error);
    }
    return PromisePrototypeThen(closed, () => {
      operations.settled();
      return result;
    }, (error) => {
      operations.settled();
      throw error;
    });
  }

  function doThrow(error) {
    if (state !== kActive) {
      state = kDone;
      operations.settled();
      return PromiseReject(error);
    }
    const { promise, reject } = PromiseWithResolvers();
    fail(reject, error);
    return promise;
  }

  return self;
}

/**
 * Compute the minimum cursor across a set of consumers and count how many
 * consumers are at that cursor.
 * @param {Set} consumers - Set of objects with a `cursor` property
 * @param {number} fallback - Cursor to return when set is empty
 * @returns {{ minCursor: number, minCursorConsumers: number }}
 */
// The result of getMinCursor(), reused: it runs whenever the slowest
// consumer of a share or broadcast advances, which can be once per batch,
// and its callers read the result at once.
const minCursorResult = { __proto__: null, minCursor: 0, minCursorConsumers: 0 };

function getMinCursor(consumers, fallback) {
  let minCursor = fallback;
  let minCursorConsumers = 0;
  for (const consumer of consumers) {
    if (consumer.cursor < minCursor) {
      minCursor = consumer.cursor;
      minCursorConsumers = 1;
    } else if (consumer.cursor === minCursor) {
      minCursorConsumers++;
    }
  }
  minCursorResult.minCursor = minCursor;
  minCursorResult.minCursorConsumers = minCursorConsumers;
  return minCursorResult;
}

/**
 * Convert a chunk (string or Uint8Array) to Uint8Array.
 * Strings are UTF-8 encoded.
 * @param {Uint8Array|string} chunk
 * @returns {Uint8Array}
 */
function toUint8Array(chunk) {
  if (typeof chunk === 'string') {
    return encodeString(chunk);
  }
  if (!isUint8Array(chunk)) {
    throw new ERR_INVALID_ARG_TYPE('chunk', ['string', 'Uint8Array'], chunk);
  }
  return chunk;
}

// Byte views are accepted with their byteLength, and rejected when used if
// it has changed: if they were detached (byteLength 0), resized with a
// length-tracking view, or shrunk out of bounds. What was accounted for a
// view is then what is there. The byteLength is read from the view alone,
// without its buffer: reading the buffer of a small typed array that V8
// keeps on the heap moves its contents to a new ArrayBuffer.
//
// Byte views and batch entries are created for every chunk and every batch,
// so like IterResult they are constructed rather than created as
// `{ __proto__: null, ... }` literals (which are dictionary-mode objects),
// and their prototype is an empty null-prototype object.
function FixedByteView(value, byteLength) {
  this.value = value;
  this.byteLength = byteLength;
}
FixedByteView.prototype = ObjectFreeze({ __proto__: null });

function BatchEntry(views, byteLength) {
  this.views = views;
  this.byteLength = byteLength;
}
BatchEntry.prototype = ObjectFreeze({ __proto__: null });

// Waiters for reads, writes and drains are queued whenever a stream has
// to wait, which can be once per chunk.
function PendingRequest(resolve, reject) {
  this.resolve = resolve;
  this.reject = reject;
}
PendingRequest.prototype = ObjectFreeze({ __proto__: null });

function PendingWrite(batch, resolve, reject) {
  this.batch = batch;
  this.resolve = resolve;
  this.reject = reject;
}
PendingWrite.prototype = ObjectFreeze({ __proto__: null });

function snapshotByteView(value) {
  return new FixedByteView(value, TypedArrayPrototypeGetByteLength(value));
}

function throwByteViewChanged() {
  throw new ERR_INVALID_STATE.TypeError(
    'Byte view was resized or detached after being accepted');
}

function checkByteLength(value, byteLength) {
  if (TypedArrayPrototypeGetByteLength(value) !== byteLength) {
    throwByteViewChanged();
  }
  return value;
}

function validateByteView(snapshot) {
  return checkByteLength(snapshot.value, snapshot.byteLength);
}

/**
 * Call `method` on `receiver` with the byte view `value`, and throw if the
 * call resized or detached it, as validateByteView() does for a snapshot
 * taken just before the call, without allocating one.
 * @param {Uint8Array} value
 * @param {Function} method
 * @param {object} receiver
 * @returns {any} The result of the call.
 */
function callWithByteView(value, method, receiver) {
  const byteLength = TypedArrayPrototypeGetByteLength(value);
  const result = FunctionPrototypeCall(method, receiver, value);
  if (TypedArrayPrototypeGetByteLength(value) !== byteLength) {
    throwByteViewChanged();
  }
  return result;
}

// States of the hand-written async iterators that replace async generators
// on hot paths.
const kStart = 0;
const kActive = 1;
const kDone = 2;

class QueuedOperation {
  constructor(method, arg, resolve, reject) {
    this.method = method;
    this.arg = arg;
    this.resolve = resolve;
    this.reject = reject;
  }
}

/**
 * Serializes the operations of a hand-written async iterator the way an
 * async generator queues its requests: an operation started while another
 * is in progress waits until it has settled.
 * @returns {{ run: Function, settled: Function, idle: Function,
 *   flush: Function }}
 */
function createOperationQueue() {
  let busy = false;
  // Created on first use, then kept: queued operations, a RingBuffer of
  // QueuedOperation, since as many can be queued as calls are made.
  let queue = null;

  function drain() {
    if (busy || queue === null || queue.length === 0) return;
    const { method, arg, resolve, reject } = queue.shift();
    busy = true;
    PromisePrototypeThen(method(arg), resolve, reject);
  }

  return {
    __proto__: null,
    // Run `method(arg)`, which returns a promise and must call settled()
    // once its result is known, now or after the operations before it.
    run(method, arg) {
      if (busy || (queue !== null && queue.length !== 0)) {
        const promise = newPendingPromise();
        const resolve = takeResolve();
        const reject = takeReject();
        queue ??= new RingBuffer();
        queue.push(new QueuedOperation(method, arg, resolve, reject));
        return promise;
      }
      busy = true;
      return method(arg);
    },
    settled() {
      busy = false;
      if (queue !== null && queue.length !== 0) {
        PromisePrototypeThen(kResolvedPromise, drain);
      }
    },
    // Whether no operation is running or queued.
    idle() {
      return !busy && (queue === null || queue.length === 0);
    },
    // Settle the running operation and run the queued ones now, in order,
    // for an iterator that has just stopped: each must then call settled()
    // before it returns, as operations do once the iterator is done.
    flush() {
      busy = false;
      while (queue !== null && queue.length !== 0) {
        const { method, arg, resolve, reject } = queue.shift();
        busy = true;
        PromisePrototypeThen(method(arg), resolve, reject);
      }
    },
  };
}

// A next() or throw() call made while a throw() of a consumer waits: see
// QueuedThrow.
class QueuedCall {
  constructor(isThrow, error, resolve, reject) {
    this.isThrow = isThrow;
    this.error = error;
    this.resolve = resolve;
    this.reject = reject;
  }
}

/**
 * Serves throw() in order for an iterator whose next() calls settle in the
 * order they are made, and which settles a throw() made with no next()
 * pending at once (the iterators of push(), Broadcast.push(),
 * Share.pull() and some from() iterators). As the specification requires,
 * a throw() made while a next() is pending waits until that call, and so
 * every earlier one, has settled: the pending calls settle as they would
 * have, not with the thrown error. The throw() is then handled by
 * `stop(error)`, which stops the iterator as return() does and returns the
 * promise of the throw(). The calls made while it waits wait behind it, and
 * settle once it has: next() with the end, throw() rejecting with its
 * argument. A return() while it waits calls abandon().
 */
class QueuedThrow {
  #stop;
  // The calls waiting, the first a throw(), or null if none is.
  #calls = null;

  constructor(stop) {
    this.#stop = stop;
  }

  // Whether a throw() is waiting: later calls then go through this.
  get waiting() {
    return this.#calls !== null;
  }

  // throw(error) while a next() is pending, `last` being the promise of the
  // last next() call, or while a throw() is waiting.
  throw(error, last) {
    const promise = newPendingPromise();
    const call = new QueuedCall(true, error, takeResolve(), takeReject());
    if (this.#calls === null) {
      this.#calls = new RingBuffer(1);
      PromisePrototypeThen(last, this.#onSettled, this.#onSettled);
    }
    this.#calls.push(call);
    return promise;
  }

  // next() while a throw() is waiting.
  next() {
    const promise = newPendingPromise();
    this.#calls.push(new QueuedCall(false, undefined, takeResolve(),
                                    takeReject()));
    return promise;
  }

  // return() while a throw() is waiting: the waiting calls settle at once.
  abandon() {
    const calls = this.#calls;
    if (calls === null) return;
    this.#calls = null;
    settleQueuedCalls(calls);
  }

  #onSettled = () => {
    const calls = this.#calls;
    if (calls === null) return;  // Abandoned.
    this.#calls = null;
    const first = calls.shift();
    let result;
    try {
      result = this.#stop(first.error);
    } catch (error) {
      result = PromiseReject(error);
    }
    // The calls after it settle once it has.
    PromisePrototypeThen(result, (value) => {
      first.resolve(value);
      settleQueuedCalls(calls);
    }, (error) => {
      first.reject(error);
      settleQueuedCalls(calls);
    });
  };
}
ObjectSetPrototypeOf(QueuedThrow.prototype, null);

function settleQueuedCalls(calls) {
  while (calls.length > 0) {
    const call = calls.shift();
    if (call.isThrow) {
      call.reject(call.error);
    } else {
      call.resolve(new IterResult(true, undefined));
    }
  }
}

/**
 * Validate an explicit `budget` option. The spec only requires the default
 * budget to be at least 16384 bytes; any positive explicit budget is valid.
 * @param {unknown} budget
 */
function validateBudget(budget) {
  validateInteger(budget, 'options.budget', 1);
}

/**
 * Append a chunk to `chunks` for later concatenation, and its byteLength to
 * `byteLengths`, to detect that it was resized or detached in the meantime
 * as validateByteView() does, without an object for every chunk.
 * @param {Uint8Array[]} chunks
 * @param {number[]} byteLengths
 * @param {Uint8Array} value
 * @returns {number} The byteLength of `value`.
 */
function recordChunk(chunks, byteLengths, value) {
  const byteLength = TypedArrayPrototypeGetByteLength(value);
  chunks[chunks.length] = value;
  byteLengths[byteLengths.length] = byteLength;
  return byteLength;
}

/**
 * Validate chunks recorded with recordChunk().
 * @param {Uint8Array[]} chunks
 * @param {number[]} byteLengths
 * @returns {Uint8Array[]} `chunks`
 */
function validateRecordedChunks(chunks, byteLengths) {
  for (let i = 0; i < chunks.length; i++) {
    if (TypedArrayPrototypeGetByteLength(chunks[i]) !== byteLengths[i]) {
      throwByteViewChanged();
    }
  }
  return chunks;
}

// A batch accepted for writing one chunk at a time: its chunks, and their
// byteLengths when accepted (see snapshotFixedBatch()).
function FixedBatch(chunks, byteLengths, byteLength) {
  this.chunks = chunks;
  this.byteLengths = byteLengths;
  this.byteLength = byteLength;
}
FixedBatch.prototype = ObjectFreeze({ __proto__: null });

/**
 * Snapshot a batch of Uint8Arrays like createBatchEntry(), without an object
 * for every chunk: their byteLengths are recorded in an array. Check a chunk
 * with checkFixedBatchChunk() before and after using it.
 * @param {Uint8Array[]} chunks
 * @returns {FixedBatch}
 */
function snapshotFixedBatch(chunks) {
  // An accessor can change the input between reads, and slice() can
  // expose its result through Symbol.species. Keep a private snapshot
  // of exactly the views whose lengths are recorded, including on resume.
  const count = chunks.length;
  const values = new Array(count);
  const byteLengths = new Array(count);
  let byteLength = 0;
  for (let i = 0; i < count; i++) {
    const chunk = chunks[i];
    const length = TypedArrayPrototypeGetByteLength(chunk);
    values[i] = chunk;
    byteLengths[i] = length;
    byteLength += length;
  }
  return new FixedBatch(values, byteLengths, byteLength);
}

function checkFixedBatchChunk(batch, index) {
  return checkByteLength(batch.chunks[index], batch.byteLengths[index]);
}

function createBatchEntry(chunks) {
  const views = new Array(chunks.length);
  let byteLength = 0;
  for (let i = 0; i < chunks.length; i++) {
    const view = snapshotByteView(chunks[i]);
    views[i] = view;
    byteLength += view.byteLength;
  }
  return new BatchEntry(views, byteLength);
}

// The entry a buffer (push(), broadcast(), share()) keeps for a written or
// read batch: for a single chunk, its FixedByteView, which has the
// byteLength a BatchEntry has, rather than a BatchEntry and an array of
// views. A batch of one chunk is the common case. The two are told apart
// by `views`, which a FixedByteView lacks; validateBatchEntry() and
// splitBatchEntry() take either.
function createEntry(chunks) {
  if (chunks.length === 1) return snapshotByteView(chunks[0]);
  return createBatchEntry(chunks);
}

/**
 * Split a batch entry into consecutive entries that are each smaller than
 * `limit` bytes, preserving chunk order. A single chunk of `limit` bytes or
 * more forms an entry on its own. Returns `undefined` if no split is needed.
 * @param {{ views: object[], byteLength: number }} entry
 * @param {number} limit
 * @returns {Array<{ views: object[], byteLength: number }>|undefined}
 */
function splitBatchEntry(entry, limit) {
  const { views } = entry;
  if (entry.byteLength < limit || views === undefined || views.length < 2) {
    return undefined;
  }
  const entries = [];
  let current = [];
  let byteLength = 0;
  for (let i = 0; i < views.length; i++) {
    const view = views[i];
    if (current.length > 0 && byteLength + view.byteLength >= limit) {
      entries[entries.length] = new BatchEntry(current, byteLength);
      current = [];
      byteLength = 0;
    }
    current[current.length] = view;
    byteLength += view.byteLength;
  }
  entries[entries.length] = new BatchEntry(current, byteLength);
  return entries;
}

function validateBatchEntry(entry) {
  const views = entry.views;
  if (views === undefined) return [validateByteView(entry)];
  const chunks = new Array(views.length);
  for (let i = 0; i < views.length; i++) {
    chunks[i] = validateByteView(views[i]);
  }
  return chunks;
}

function copyBytes(chunk) {
  const copy = new Uint8Array(TypedArrayPrototypeGetByteLength(chunk));
  TypedArrayPrototypeSet(copy, chunk);
  return copy;
}

// V8 keeps typed arrays of up to this many bytes on the heap, without an
// ArrayBuffer, until their buffer is read. Larger ones always have one.
const kMaxOnHeapByteLength = 64;

/**
 * Whether `buffer` is a fixed-length, non-shared ArrayBuffer that is not
 * detached, whose bytes are received without a copy. `byteLength` is what
 * the receiver covers: only when it is 0 can the buffer be detached.
 * @param {ArrayBuffer|SharedArrayBuffer} buffer
 * @param {number} byteLength
 * @returns {boolean}
 */
function isFixedArrayBuffer(buffer, byteLength) {
  try {
    // The resizable getter is an ArrayBuffer brand check: it throws for a
    // SharedArrayBuffer, which saves a separate check on this hot path.
    if (ArrayBufferPrototypeGetResizable(buffer)) return false;
  } catch {
    return false;
  }
  return byteLength !== 0 || !ArrayBufferPrototypeGetDetached(buffer);
}

/**
 * Whether `value` is a Uint8Array that is received as it is: one that is
 * not backed by a SharedArrayBuffer or a resizable ArrayBuffer, and not
 * detached. receiveBytes() copies or rejects the others.
 * @param {any} value
 * @returns {boolean}
 */
function isFixedUint8Array(value) {
  return fixedUint8ArrayLength(value) !== -1;
}

// Return the checked byte length, or -1 if the value needs conversion.
function fixedUint8ArrayLength(value) {
  if (!isUint8Array(value)) return -1;
  const byteLength = TypedArrayPrototypeGetByteLength(value);
  // A typed array without a buffer is on the heap: neither shared,
  // resizable nor detached. Reading its buffer would move its contents to
  // a new ArrayBuffer.
  if (byteLength <= kMaxOnHeapByteLength &&
      !arrayBufferViewHasBuffer(value)) {
    return byteLength;
  }
  return isFixedArrayBuffer(TypedArrayPrototypeGetBuffer(value), byteLength) ?
    byteLength : -1;
}

/**
 * Receive bytes from an ArrayBuffer, a SharedArrayBuffer or an
 * ArrayBufferView, as a Uint8Array. Shared and resizable memory is copied,
 * so that what was received cannot change or be resized afterwards; other
 * buffers are not. Throws a TypeError for a detached buffer.
 * @param {ArrayBuffer|SharedArrayBuffer|ArrayBufferView} source
 * @returns {Uint8Array}
 */
function receiveBytes(source) {
  if (isFixedUint8Array(source)) return source;
  let buffer;
  let byteOffset = 0;
  let byteLength;
  if (isAnyArrayBuffer(source)) {
    buffer = source;
  } else if (isTypedArray(source)) {
    buffer = TypedArrayPrototypeGetBuffer(source);
    byteOffset = TypedArrayPrototypeGetByteOffset(source);
    byteLength = TypedArrayPrototypeGetByteLength(source);
  } else {
    buffer = DataViewPrototypeGetBuffer(source);
    try {
      byteOffset = DataViewPrototypeGetByteOffset(source);
      byteLength = DataViewPrototypeGetByteLength(source);
    } catch {
      // The buffer is detached, or the view is out of bounds of a shrunk
      // resizable buffer: like a typed array, it covers no bytes.
      byteOffset = 0;
      byteLength = 0;
    }
  }
  // A byteLength of 0 for a buffer has its detached state checked.
  const fixed = isFixedArrayBuffer(buffer, byteLength ?? 0);
  if (!fixed && !isSharedArrayBuffer(buffer) &&
      ArrayBufferPrototypeGetDetached(buffer)) {
    throw new ERR_INVALID_STATE.TypeError(
      'Cannot receive bytes from a detached ArrayBuffer');
  }
  // For a buffer, a view of all of it: what it currently covers.
  const view = byteLength === undefined ?
    new Uint8Array(buffer) : new Uint8Array(buffer, byteOffset, byteLength);
  return fixed ? view : copyBytes(view);
}

/**
 * Concatenate multiple Uint8Arrays into a single Uint8Array.
 * @param {Uint8Array[]} chunks
 * @returns {Uint8Array}
 */
function concatBytes(chunks) {
  // Empty stream: return zero-length Uint8Array
  if (chunks.length === 0) {
    return new Uint8Array(0);
  }
  // Single chunk: return directly if it covers the entire backing buffer,
  // otherwise return a copy
  if (chunks.length === 1) {
    const chunk = chunks[0];
    // If non-zero offset, skip the remaining buffer checks.
    if (TypedArrayPrototypeGetByteOffset(chunk) === 0) {
      const buf = TypedArrayPrototypeGetBuffer(chunk);
      if (
        !isSharedArrayBuffer(buf) &&
        TypedArrayPrototypeGetByteLength(chunk) ===
          ArrayBufferPrototypeGetByteLength(buf)
      ) {
        return chunk;
      }
    }
    return copyBytes(chunk);
  }
  // Multiple chunks: concatenate
  let totalByteLength = 0;
  for (let i = 0; i < chunks.length; i++) {
    totalByteLength += TypedArrayPrototypeGetByteLength(chunks[i]);
  }
  const concatenated = new Uint8Array(totalByteLength);
  let offset = 0;
  for (let i = 0; i < chunks.length; i++) {
    TypedArrayPrototypeSet(concatenated, chunks[i], offset);
    offset += TypedArrayPrototypeGetByteLength(chunks[i]);
  }
  return concatenated;
}

// Conversion contexts for the per-write paths. The converters only read
// them (to build error messages), so they are shared rather than allocated
// on every write.
const kChunkContext = ObjectFreeze({ __proto__: null, context: 'chunk' });
const kChunksContext = ObjectFreeze({ __proto__: null, context: 'chunks' });
const kWriteOptionsContext =
  ObjectFreeze({ __proto__: null, context: 'options' });

/**
 * Convert an iterable of Writer chunks (strings, buffers and views, or
 * values converted to strings) to a Uint8Array[].
 * Always returns a fresh copy of the array.
 * @param {Iterable<any>} chunks
 * @returns {Uint8Array[]}
 */
function convertChunks(chunks) {
  chunks = converters.WriterChunkSequence(chunks, kChunksContext);
  const len = chunks.length;
  const result = new Array(len);
  for (let i = 0; i < len; i++) {
    result[i] = writerChunkToUint8Array(chunks[i]);
  }
  return result;
}

/**
 * Validate Writer options and return options.signal.
 * @param {object|undefined} options
 * @returns {AbortSignal|undefined}
 */
function getWriterSignal(options) {
  // Writes are hot, and converting undefined or null creates an empty
  // dictionary, which has no signal.
  if (options === undefined || options === null) return undefined;
  return converters.WriteOptions(options, kWriteOptionsContext).signal;
}

// A converted WriterChunk to a Uint8Array: a string is UTF-8 encoded, and
// bytes are received (see receiveBytes()).
function writerChunkToUint8Array(chunk) {
  if (typeof chunk === 'string') return encodeString(chunk);
  return receiveBytes(chunk);
}

function toWriterUint8Array(chunk) {
  return writerChunkToUint8Array(
    converters.WriterChunk(chunk, kChunkContext));
}

/**
 * Check if a value implements a Symbol-keyed protocol (has a function
 * at the given symbol key).
 * @param {unknown} value
 * @param {symbol} symbol
 * @returns {boolean}
 */
function getProtocolMethod(value, symbol) {
  // Functions are objects too, and may implement the protocols.
  if (value === null ||
      (typeof value !== 'object' && typeof value !== 'function') ||
      !(symbol in value)) {
    return undefined;
  }
  const method = value[symbol];
  return typeof method === 'function' ? method : undefined;
}

function hasProtocol(value, symbol) {
  return getProtocolMethod(value, symbol) !== undefined;
}

const transformRecords = new SafeWeakSet();

/**
 * Read and retain a stateful transform's callable exactly once.
 * @param {unknown} value
 * @returns {Function|object|undefined}
 */
function snapshotTransform(value) {
  if (typeof value === 'function') return value;
  if (transformRecords.has(value)) return value;

  const transform = value?.transform;
  if (typeof transform !== 'function') return undefined;

  const record = {
    __proto__: null,
    transform,
    receiver: value,
    [kValidatedTransform]: value[kValidatedTransform],
  };
  transformRecords.add(record);
  return record;
}

/**
 * Check if a value is a stateful transform object (has a transform method).
 * @param {unknown} value
 * @returns {boolean}
 */
function isTransformObject(value) {
  return transformRecords.has(value) || typeof value?.transform === 'function';
}

/**
 * Check if a value is a valid transform (function or transform object).
 * @param {unknown} value
 * @returns {boolean}
 */
function isTransform(value) {
  return typeof value === 'function' || isTransformObject(value);
}

/**
 * Parse variadic arguments for pull/pullSync.
 * Returns { transforms, options }
 * @param {Array} args
 * @returns {{ transforms: Array, options: unknown }}
 */
function parsePullArgs(args) {
  if (args.length === 0) {
    return { __proto__: null, transforms: [], options: undefined };
  }

  let transforms;
  let options;
  const last = args[args.length - 1];
  const lastTransform = snapshotTransform(last);
  if (lastTransform === undefined) {
    transforms = ArrayPrototypeSlice(args, 0, -1);
    options = last;
  } else {
    transforms = ArrayPrototypeSlice(args);
    transforms[transforms.length - 1] = lastTransform;
    options = undefined;
  }

  for (let i = 0; i < transforms.length; i++) {
    const transform = snapshotTransform(transforms[i]);
    if (transform === undefined) {
      throw new ERR_INVALID_ARG_TYPE(
        `transforms[${i}]`, ['Function', 'Object with transform()'],
        transforms[i]);
    }
    transforms[i] = transform;
  }

  return { __proto__: null, transforms, options };
}

/**
 * Validate backpressure option value.
 * @param {string} value
 */
function validateBackpressure(value) {
  validateOneOf(value, 'options.backpressure', [
    'strict',
    'unbounded',
    'drop-oldest',
    'drop-newest',
  ]);
}

module.exports = {
  IterResult,
  kActive,
  kDone,
  kStart,
  PendingRequest,
  PendingWrite,
  PipelineAbort,
  QueuedThrow,
  kMultiConsumerDefaultBudget,
  kPushDefaultBudget,
  kResolvedPromise,
  newPendingPromise,
  newResolveOnlyPromise,
  takeReject,
  takeResolve,
  callWithByteView,
  concatBytes,
  createAbortedIterable,
  createOperationQueue,
  convertChunks,
  checkByteLength,
  checkFixedBatchChunk,
  createBatchEntry,
  createEntry,
  snapshotFixedBatch,
  recordChunk,
  splitBatchEntry,
  getProtocolMethod,
  getWriterSignal,
  getMinCursor,
  hasProtocol,
  isTransform,
  isTransformObject,
  onSignalAbort,
  parsePullArgs,
  raceSignal,
  snapshotTransform,
  toUint8Array,
  toWriterUint8Array,
  fixedUint8ArrayLength,
  isFixedUint8Array,
  receiveBytes,
  validateBackpressure,
  validateBatchEntry,
  validateBudget,
  validateRecordedChunks,
  throwByteViewChanged,
  validateByteView,
  snapshotByteView,
  yieldAbortable,
};
