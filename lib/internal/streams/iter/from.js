'use strict';

// New Streams API - from() and fromSync()
//
// Creates normalized byte stream iterables from various input types.
// Handles recursive flattening of nested iterables and protocol conversions.

const {
  ArrayBufferIsView,
  ArrayIsArray,
  ArrayPrototypeEvery,
  ArrayPrototypeSlice,
  FunctionPrototypeCall,
  ObjectFreeze,
  ObjectGetOwnPropertyDescriptor,
  ObjectGetPrototypeOf,
  ObjectSetPrototypeOf,
  PromisePrototypeThen,
  PromiseReject,
  PromiseResolve,
  Symbol,
  SymbolAsyncIterator,
  SymbolIterator,
  TypedArrayPrototypeGetByteLength,
} = primordials;

const { markPromiseAsHandled } = internalBinding('util');

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
    ERR_INVALID_RETURN_VALUE,
  },
} = require('internal/errors');
const { lazyDOMException } = require('internal/util');

const {
  isAnyArrayBuffer,
  isGeneratorObject,
  isPromise,
} = require('internal/util/types');

const {
  kValidatedSource,
  toStreamable,
  toAsyncStreamable,
} = require('internal/streams/iter/types');

const { RingBuffer } = require('internal/streams/iter/ringbuffer');

const {
  IterResult,
  PendingRequest,
  QueuedThrow,
  kActive,
  kDone,
  kResolvedPromise,
  newPendingPromise,
  takeReject,
  takeResolve,
  kStart,
  checkByteLength,
  createOperationQueue,
  fixedUint8ArrayLength,
  getProtocolMethod,
  isFixedUint8Array,
  receiveBytes,
  toUint8Array,
} = require('internal/streams/iter/utils');

// Maximum number of chunks to yield per batch from from()/fromSync().
// Bounds peak memory when arrays flow through transforms, which must
// allocate output for the entire batch at once.
const FROM_BATCH_SIZE = 128;
// Maximum number of toStreamable / toAsyncStreamable conversions applied
// one after the other to a value, so that a value whose conversion returns
// itself (or a cycle of such values) fails with an error rather than by
// exhausting the stack.
const kMaxStreamableDepth = 100;

/**
 * Return the depth of a value obtained by a toStreamable or
 * toAsyncStreamable conversion of a value at `depth`.
 * @param {number} depth
 * @param {any} value - The value that was converted
 * @returns {number}
 */
function nextStreamableDepth(depth, value) {
  if (depth >= kMaxStreamableDepth) {
    throw new ERR_INVALID_ARG_VALUE.RangeError(
      'input', value,
      `nests more than ${kMaxStreamableDepth} toStreamable or ` +
      'toAsyncStreamable conversions');
  }
  return depth + 1;
}
// Yielded by normalizeAsyncValue() (only when `emitFlush` is true) right
// before it waits on a promise or on a nested async iterable. Callers that
// batch chunks yield whatever they have collected so far, so that chunks that
// are already available are not held back until the wait completes.
const kFlushBatch = Symbol('kFlushBatch');

/**
 * Call a toStreamable method. It converts synchronously, so a promise it
 * returns, even one that is also iterable, is rejected: asynchronous
 * conversion uses toAsyncStreamable.
 * @param {Function} method
 * @param {any} value
 * @returns {any}
 */
function callToStreamable(method, value) {
  const result = FunctionPrototypeCall(method, value);
  if (isPromise(result)) {
    throw new ERR_INVALID_ARG_TYPE(
      'value',
      ['string', 'ArrayBuffer', 'ArrayBufferView', 'Iterable', 'toStreamable'],
      result,
    );
  }
  return result;
}

function createNormalizationContext() {
  return ObjectSetPrototypeOf({
    cancelled: false,
    reason: undefined,
    resolve: null,
    suppressCleanup: false,
  }, null);
}

function cancelNormalization(context, reason, suppressCleanup = false) {
  if (context.cancelled) return;
  context.cancelled = true;
  context.reason = reason;
  context.suppressCleanup = suppressCleanup;
  context.resolve?.();
}

function throwIfNormalizationCancelled(context) {
  if (context?.cancelled) throw context.reason;
}

/**
 * Wait for `value`, but stop waiting if the normalization is cancelled.
 * Settles with the first of:
 * - `value` fulfilling: its value, or the cancellation reason if the
 *   normalization has been cancelled by then;
 * - `value` rejecting: its rejection reason;
 * - cancellation: the cancellation reason.
 * This runs for every value of a normalized async source, so it uses a
 * single promise and a single reaction on `value` rather than racing
 * promises.
 * @param {any} value
 * @param {object} [context]
 * @returns {Promise<any>|any}
 */
function waitForNormalization(value, context) {
  if (context === undefined) return value;
  const promise = newPendingPromise();
  const resolve = takeResolve();
  const reject = takeReject();
  const onCancel = () => {
    if (context.resolve === onCancel) context.resolve = null;
    reject(context.reason);
  };
  PromisePrototypeThen(
    PromiseResolve(value),
    (result) => {
      if (context.resolve === onCancel) context.resolve = null;
      if (context.cancelled) {
        reject(context.reason);
      } else {
        resolve(result);
      }
    },
    (error) => {
      if (context.resolve === onCancel) context.resolve = null;
      reject(error);
    });
  if (context.cancelled) {
    // Already cancelled: a `value` that has already settled still takes
    // precedence, as its reaction above runs first.
    PromisePrototypeThen(kResolvedPromise, onCancel);
  } else {
    context.resolve = onCancel;
  }
  return promise;
}

// The method of an iterator returned by from() for a sync iterable that reads
// the next batch synchronously when it can, for pipeTo(): see nextSyncBatch()
// in createSyncSourceNormalizer().
const kNextSyncBatch = Symbol('kNextSyncBatch');

// The method of an iterator returned by from() for an async iterable that
// reads like next(), for internal callers that stop reading when they
// cancel the normalization (pipeTo(), pull() pipelines, consumers). It
// saves the read a promise of its own: see createAsyncSourceNormalizer().
// With `releasable` true, a return() or throw() while a read is pending
// closes the source at once, as for next(), but does not settle the
// pending read early: the read settles when the source's next() does,
// rejecting with the cancellation reason, and the caller ignores it.
// Without it, the caller must not cancel while a read is pending (pipeTo()
// without a signal). The first call decides for all reads.
const kNextUncancellable = Symbol('kNextUncancellable');

// Methods of the iterator returned by yieldNormalizationAbortable(), used by
// createAsyncSourceNormalizer() for kNextUncancellable.
const kReadUncancellable = Symbol('kReadUncancellable');
const kToIterResult = Symbol('kToIterResult');
const kReadFailed = Symbol('kReadFailed');
// A read of the source that a cancellation can interrupt, for
// createAsyncSourceNormalizer(): see kRead in yieldNormalizationAbortable().
const kSetReadHandlers = Symbol('kSetReadHandlers');
const kRead = Symbol('kRead');
// What createAsyncSourceNormalizer()'s steps of reading a batch give while a
// kRead is pending, which settles the promise of next() in turn.
const kPendingRead = Symbol('kPendingRead');
// The result kReadUncancellable gives once the source is done.
const kDoneSourceResult = ObjectFreeze({ __proto__: null, value: undefined, done: true });

function createNormalizationIterator(createIterator) {
  const context = createNormalizationContext();
  const iterator = createIterator(context);
  if (iterator[kNextUncancellable] !== undefined) {
    return ObjectSetPrototypeOf({
      next(value) {
        return FunctionPrototypeCall(iterator.next, iterator, value);
      },
      return(value) {
        cancelNormalization(
          context, lazyDOMException('Aborted', 'AbortError'));
        return FunctionPrototypeCall(iterator.return, iterator, value);
      },
      // Queued after the pending calls: the normalizer cancels the
      // normalization once it runs (see doThrow()).
      throw(error) {
        return FunctionPrototypeCall(iterator.throw, iterator, error);
      },
      [kNextUncancellable](releasable) {
        return iterator[kNextUncancellable](releasable);
      },
      [SymbolAsyncIterator]() {
        return this;
      },
      [kValidatedSource]: true,
    }, null);
  }
  if (iterator[kNextSyncBatch] !== undefined) {
    return ObjectSetPrototypeOf({
      next(value) {
        return FunctionPrototypeCall(iterator.next, iterator, value);
      },
      return(value) {
        cancelNormalization(
          context, lazyDOMException('Aborted', 'AbortError'));
        return FunctionPrototypeCall(iterator.return, iterator, value);
      },
      // Queued after the pending calls: the normalizer cancels the
      // normalization once it runs (see doThrow()).
      throw(error) {
        return FunctionPrototypeCall(iterator.throw, iterator, error);
      },
      [kNextSyncBatch]() {
        return iterator[kNextSyncBatch]();
      },
      [SymbolAsyncIterator]() {
        return this;
      },
      [kValidatedSource]: true,
    }, null);
  }
  return createInterruptibleIterator(iterator, context);
}

/**
 * The iterator of from() for an iterator that queues its calls as an async
 * generator does (normalizeAsyncStreamableResult()). Calls are passed to it,
 * except return() while a next() is pending: as for the source normalizers
 * (see interrupt() in createAsyncSourceNormalizer()), the pending calls then
 * report the end at once, and the iterator is closed without waiting for it,
 * errors closing it ignored. The normalization is cancelled, which releases
 * the read the iterator is waiting for, and the later results of the
 * pending calls are ignored.
 * @param {object} iterator
 * @param {object} context
 * @returns {object}
 */
function createInterruptibleIterator(iterator, context) {
  // The settling functions of the pending next() calls, in order, and the
  // promise of the last one.
  const pending = new RingBuffer();
  let lastNext = null;
  let interrupted = false;
  // A throw() waiting for the pending calls, if any: see QueuedThrow.
  let queuedThrow = null;

  // throw() once no earlier call is pending: cancel the normalization, and
  // pass it on, which closes the source.
  function stopForThrow(error) {
    cancelNormalization(context, error, true);
    return FunctionPrototypeCall(iterator.throw, iterator, error);
  }

  function onResult(result) {
    if (pending.length > 0) pending.shift().resolve(result);
  }

  function onError(error) {
    if (pending.length > 0) pending.shift().reject(error);
  }

  return ObjectSetPrototypeOf({
    next(value) {
      if (queuedThrow?.waiting) return queuedThrow.next();
      if (interrupted) return PromiseResolve(new IterResult(true, undefined));
      let next;
      try {
        next = PromiseResolve(
          FunctionPrototypeCall(iterator.next, iterator, value));
      } catch (error) {
        return PromiseReject(error);
      }
      const promise = newPendingPromise();
      pending.push(new PendingRequest(takeResolve(), takeReject()));
      lastNext = promise;
      PromisePrototypeThen(next, onResult, onError);
      return promise;
    },
    return(value) {
      cancelNormalization(
        context, lazyDOMException('Aborted', 'AbortError'));
      if (interrupted || pending.length === 0) {
        queuedThrow?.abandon();
        return FunctionPrototypeCall(iterator.return, iterator, value);
      }
      interrupted = true;
      while (pending.length > 0) {
        pending.shift().resolve(new IterResult(true, undefined));
      }
      // A throw() waiting for them rejects with its argument.
      queuedThrow?.abandon();
      let closed;
      try {
        closed = FunctionPrototypeCall(iterator.return, iterator);
      } catch {
        // Ignored, see above.
        return PromiseResolve(new IterResult(true, value));
      }
      markPromiseAsHandled(PromiseResolve(closed));
      return PromiseResolve(new IterResult(true, value));
    },
    // Waits for the pending next() calls, as the iterator would, but
    // without passing later calls on before the throw() has run.
    throw(error) {
      if (queuedThrow?.waiting || pending.length > 0) {
        queuedThrow ??= new QueuedThrow(stopForThrow);
        return queuedThrow.throw(error, lastNext);
      }
      return stopForThrow(error);
    },
    [SymbolAsyncIterator]() {
      return this;
    },
    [kValidatedSource]: true,
  }, null);
}

function createNormalizationSource(createIterator) {
  return {
    __proto__: null,
    [SymbolAsyncIterator]() {
      return createNormalizationIterator(createIterator);
    },
    [kValidatedSource]: true,
  };
}

// =============================================================================
// Type Guards and Detection
// =============================================================================

/**
 * Check if value is a primitive chunk (string, ArrayBuffer, or ArrayBufferView).
 * @returns {boolean}
 */
function isPrimitiveChunk(value) {
  return typeof value === 'string' || isAnyArrayBuffer(value) || ArrayBufferIsView(value);
}

/**
 * Check if value is a sync iterable (has Symbol.iterator).
 * @returns {boolean}
 */
function isSyncIterable(value) {
  // We do not consider regular strings to be sync iterables in this context.
  // We don't care about boxed strings (String objects) since they are uncommon.
  return typeof value !== 'string' &&
      typeof value?.[SymbolIterator] === 'function';
}

/**
 * Check if value is an async iterable (has Symbol.asyncIterator).
 * @returns {boolean}
 */
function isAsyncIterable(value) {
  return typeof value?.[SymbolAsyncIterator] === 'function';
}

// =============================================================================
// Primitive Conversion
// =============================================================================

/**
 * Convert a primitive chunk to Uint8Array.
 * - string: UTF-8 encoded
 * - ArrayBuffer, SharedArrayBuffer, ArrayBufferView: received as bytes;
 *   see receiveBytes()
 * @param {string|ArrayBuffer|ArrayBufferView} chunk
 * @returns {Uint8Array}
 */
function primitiveToUint8Array(chunk) {
  if (typeof chunk === 'string') {
    return toUint8Array(chunk);
  }
  return receiveBytes(chunk);
}

/**
 * Convert an ArrayBuffer, SharedArrayBuffer or ArrayBufferView to a
 * Uint8Array. A view of shared or resizable memory is copied; other views
 * are not.
 * @param {ArrayBuffer|SharedArrayBuffer|ArrayBufferView} chunk
 * @returns {Uint8Array}
 */
function arrayBufferViewToUint8Array(chunk) {
  return receiveBytes(chunk);
}

// =============================================================================
// Sync Normalization (for fromSync and sync contexts)
// =============================================================================

/**
 * Normalize a sync streamable yield value to Uint8Array chunks.
 * Recursively flattens arrays, iterables, and protocol conversions.
 * @yields {Uint8Array}
 */
function* normalizeSyncValue(value, depth = 0) {
  // Handle primitives
  if (isPrimitiveChunk(value)) {
    yield primitiveToUint8Array(value);
    return;
  }

  // Handle ToStreamable protocol
  const streamableMethod = getProtocolMethod(value, toStreamable);
  if (streamableMethod !== undefined) {
    const nextDepth = nextStreamableDepth(depth, value);
    const result = callToStreamable(streamableMethod, value);
    yield* normalizeSyncValue(result, nextDepth);
    return;
  }

  // Handle arrays (which are also iterable, but check first for efficiency)
  if (ArrayIsArray(value)) {
    for (let i = 0; i < value.length; i++) {
      yield* normalizeSyncValue(value[i], depth);
    }
    return;
  }

  // Handle other sync iterables
  if (isSyncIterable(value)) {
    for (const item of value) {
      yield* normalizeSyncValue(item, depth);
    }
    return;
  }

  // Reject: no valid conversion
  throw new ERR_INVALID_ARG_TYPE(
    'value',
    ['string', 'ArrayBuffer', 'ArrayBufferView', 'Iterable', 'toStreamable'],
    value,
  );
}

/**
 * Append the chunks of `value`, normalized as normalizeSyncValue() does, to
 * `batch`. The items of an array or iterable that are strings or buffers
 * (the common case) are appended without a generator each.
 * @param {Uint8Array[]} batch
 * @param {any} value
 */
function appendSyncValueChunks(batch, value) {
  if (isPrimitiveChunk(value) ||
      getProtocolMethod(value, toStreamable) !== undefined ||
      !isSyncIterable(value)) {
    for (const chunk of normalizeSyncValue(value)) {
      batch[batch.length] = chunk;
    }
    return;
  }
  if (ArrayIsArray(value)) {
    for (let i = 0; i < value.length; i++) {
      appendSyncItemChunks(batch, value[i]);
    }
    return;
  }
  for (const item of value) {
    appendSyncItemChunks(batch, item);
  }
}

function appendSyncItemChunks(batch, item) {
  if (isPrimitiveChunk(item)) {
    batch[batch.length] = primitiveToUint8Array(item);
    return;
  }
  for (const chunk of normalizeSyncValue(item)) {
    batch[batch.length] = chunk;
  }
}

/**
 * Check if value is already a Uint8Array[] batch (fast path): one whose
 * chunks are received as they are (see isFixedUint8Array()).
 * @returns {boolean}
 */
function isUint8ArrayBatch(value) {
  if (!ArrayIsArray(value)) return false;
  const len = value.length;
  if (len === 0) return true;
  // Fast path: single-element batch (most common from transforms)
  if (len === 1) return isFixedUint8Array(value[0]);
  // Check first and last before iterating all elements
  if (!isFixedUint8Array(value[0]) || !isFixedUint8Array(value[len - 1])) return false;
  if (len === 2) return true;
  for (let i = 1; i < len - 1; i++) {
    if (!isFixedUint8Array(value[i])) return false;
  }
  return true;
}

function* yieldBoundedBatch(batch) {
  if (batch.length === 0) {
    return;
  }
  if (batch.length <= FROM_BATCH_SIZE) {
    yield batch;
    return;
  }
  for (let i = 0; i < batch.length; i += FROM_BATCH_SIZE) {
    yield ArrayPrototypeSlice(batch, i, i + FROM_BATCH_SIZE);
  }
}

function validateNextResult(result) {
  if ((typeof result !== 'object' && typeof result !== 'function') ||
      result === null) {
    throw new ERR_INVALID_RETURN_VALUE(
      'an object', 'iterator.next()', result);
  }
}

function yieldNormalizationAbortable(source, context) {
  if (context === undefined) return source;
  return {
    __proto__: null,
    [SymbolAsyncIterator]() {
      const iteratorMethod = source[SymbolAsyncIterator];
      const iterator = FunctionPrototypeCall(iteratorMethod, source);
      const nextMethod = iterator.next;
      let completed = false;
      let closed = false;
      let reading = false;

      async function closeSource(suppressError) {
        if (closed) return;
        closed = true;
        completed = true;

        if (suppressError) {
          try {
            const returnMethod = iterator.return;
            if (typeof returnMethod === 'function') {
              const cleanup = PromisePrototypeThen(
                PromiseResolve(),
                () => FunctionPrototypeCall(returnMethod, iterator));
              markPromiseAsHandled(cleanup);
            }
          } catch {
            // Cancellation has precedence over source cleanup errors.
          }
          return;
        }

        const returnMethod = iterator.return;
        if (typeof returnMethod === 'function') {
          const result = await FunctionPrototypeCall(returnMethod, iterator);
          if ((typeof result !== 'object' && typeof result !== 'function') ||
              result === null) {
            throw new ERR_INVALID_RETURN_VALUE(
              'an object', 'iterator.return()', result);
          }
        }
      }

      // Settle a pending next() with a result of the source's next(). Throws
      // (to be handled by the caller) like the checks it replaces would.
      function toIterResult(result) {
        throwIfNormalizationCancelled(context);
        validateNextResult(result);
        if (result.done) {
          reading = false;
          throwIfNormalizationCancelled(context);
          completed = true;
          closed = true;
          return new IterResult(true, result.value);
        }
        const value = result.value;
        reading = false;
        throwIfNormalizationCancelled(context);
        return new IterResult(false, value);
      }

      function onUncancellableResult(result) {
        try {
          return toIterResult(result);
        } catch (error) {
          reading = false;
          throw error;
        }
      }

      // The handlers of kRead, set once by kSetReadHandlers, and whether a
      // kRead is pending.
      let onRead = null;
      let onReadError = null;
      let readPending = false;

      // Fail a kRead, closing the source first if the normalization has
      // been cancelled.
      function failRead(error) {
        if (context.cancelled) {
          PromisePrototypeThen(closeSource(true), () => {
            reading = false;
            onReadError(error);
          });
          return;
        }
        reading = false;
        onReadError(error);
      }

      // context.resolve while a kRead is pending.
      function onReadCancelled() {
        if (!readPending) return;
        readPending = false;
        context.resolve = null;
        failRead(context.reason);
      }

      function onReadResult(result) {
        if (!readPending) return;
        readPending = false;
        if (context.resolve === onReadCancelled) context.resolve = null;
        let iterResult;
        try {
          iterResult = toIterResult(result);
        } catch (error) {
          failRead(error);
          return;
        }
        onRead(iterResult);
      }

      function onReadRejected(error) {
        if (!readPending) return;
        readPending = false;
        if (context.resolve === onReadCancelled) context.resolve = null;
        failRead(error);
      }

      // Reject a pending next(), closing the source first if the
      // normalization has been cancelled.
      function rejectNext(reject, error) {
        if (context.cancelled) {
          PromisePrototypeThen(closeSource(true), () => {
            reading = false;
            reject(error);
          });
          return;
        }
        reading = false;
        reject(error);
      }

      return ObjectSetPrototypeOf({
        // next() runs for every value of the source, so instead of being an
        // async function awaiting waitForNormalization(), it waits for the
        // source with a single promise, which a cancellation rejects
        // directly.
        next() {
          if (completed) {
            return PromiseResolve(new IterResult(true, undefined));
          }
          if (context.cancelled) return PromiseReject(context.reason);
          reading = true;

          const promise = newPendingPromise();
          const resolve = takeResolve();
          const reject = takeReject();
          let next;
          try {
            next = FunctionPrototypeCall(nextMethod, iterator);
          } catch (error) {
            rejectNext(reject, error);
            return promise;
          }
          // The first of the source's result and a cancellation settles
          // next(); whichever comes later is ignored.
          let settled = false;
          const onCancel = () => {
            if (settled) return;
            settled = true;
            if (context.resolve === onCancel) context.resolve = null;
            rejectNext(reject, context.reason);
          };
          context.resolve = onCancel;
          PromisePrototypeThen(
            PromiseResolve(next),
            (result) => {
              if (settled) return;
              settled = true;
              if (context.resolve === onCancel) context.resolve = null;
              let iterResult;
              try {
                iterResult = toIterResult(result);
              } catch (error) {
                rejectNext(reject, error);
                return;
              }
              resolve(iterResult);
            },
            (error) => {
              if (settled) return;
              settled = true;
              if (context.resolve === onCancel) context.resolve = null;
              rejectNext(reject, error);
            });
          return promise;
        },
        // Like next(), for a caller that ignores the read if it cancels the
        // normalization while the read is pending (see kNextUncancellable),
        // in two parts so that the caller handles the result in the same
        // reaction: kReadUncancellable starts the read, returning a promise
        // for the source's result, and the caller passes that result to
        // kToIterResult, or calls kReadFailed if the promise rejects.
        [kReadUncancellable]() {
          if (completed) {
            return PromiseResolve(kDoneSourceResult);
          }
          if (context.cancelled) return PromiseReject(context.reason);
          reading = true;
          let next;
          try {
            next = FunctionPrototypeCall(nextMethod, iterator);
          } catch (error) {
            reading = false;
            return PromiseReject(error);
          }
          return PromiseResolve(next);
        },
        [kToIterResult]: onUncancellableResult,
        // Like next(), calling the handlers set by kSetReadHandlers instead
        // of settling a promise of its own: onRead with the result, or
        // onReadError with the error, possibly synchronously. A cancellation
        // calls onReadError with its reason. The handlers are the same for
        // every read, so that a read takes no closure, and the caller can
        // handle the result in the same reaction.
        [kSetReadHandlers](resultHandler, errorHandler) {
          onRead = resultHandler;
          onReadError = errorHandler;
        },
        [kRead]() {
          if (completed) {
            onRead(new IterResult(true, undefined));
            return;
          }
          if (context.cancelled) {
            onReadError(context.reason);
            return;
          }
          reading = true;
          let next;
          try {
            next = FunctionPrototypeCall(nextMethod, iterator);
          } catch (error) {
            failRead(error);
            return;
          }
          readPending = true;
          context.resolve = onReadCancelled;
          PromisePrototypeThen(PromiseResolve(next), onReadResult,
                               onReadRejected);
        },
        [kReadFailed]() {
          reading = false;
        },
        async return(value) {
          await closeSource(
            context.suppressCleanup || (context.cancelled && reading));
          return new IterResult(true, value);
        },
        async throw(error) {
          await closeSource(
            context.suppressCleanup || (context.cancelled && reading));
          throw error;
        },
        [SymbolAsyncIterator]() {
          return this;
        },
      }, null);
    },
  };
}

// =============================================================================
// Async Normalization (for from and async contexts)
// =============================================================================

/**
 * Normalize an async streamable yield value to Uint8Array chunks.
 * Recursively flattens arrays, iterables, async iterables, promises,
 * and protocol conversions.
 * @yields {Uint8Array}
 */
async function* normalizeAsyncValue(
  value, allowNestedAsyncStreamables = true, context, emitFlush = false,
  depth = 0) {
  throwIfNormalizationCancelled(context);

  // Handle promises first
  if (isPromise(value)) {
    if (emitFlush) yield kFlushBatch;
    const resolved = await waitForNormalization(value, context);
    yield* normalizeAsyncValue(
      resolved, allowNestedAsyncStreamables, context, emitFlush, depth);
    return;
  }

  // Handle primitives
  if (isPrimitiveChunk(value)) {
    yield primitiveToUint8Array(value);
    return;
  }

  const hasDisallowedAsyncIterator =
    !allowNestedAsyncStreamables && isAsyncIterable(value);
  const asyncStreamableMethod = hasDisallowedAsyncIterator ?
    undefined : getProtocolMethod(value, toAsyncStreamable);
  if (hasDisallowedAsyncIterator ||
      (!allowNestedAsyncStreamables && asyncStreamableMethod !== undefined)) {
    throw new ERR_INVALID_ARG_TYPE(
      'value',
      ['string', 'ArrayBuffer', 'ArrayBufferView', 'Iterable', 'toStreamable'],
      value,
    );
  }

  // Handle ToAsyncStreamable protocol (check before ToStreamable)
  if (asyncStreamableMethod !== undefined) {
    const nextDepth = nextStreamableDepth(depth, value);
    const result = FunctionPrototypeCall(asyncStreamableMethod, value);
    if (isPromise(result)) {
      if (emitFlush) yield kFlushBatch;
      yield* normalizeAsyncValue(
        await waitForNormalization(result, context),
        allowNestedAsyncStreamables,
        context,
        emitFlush,
        nextDepth);
    } else {
      yield* normalizeAsyncValue(
        result, allowNestedAsyncStreamables, context, emitFlush, nextDepth);
    }
    return;
  }

  // Handle ToStreamable protocol
  const streamableMethod = getProtocolMethod(value, toStreamable);
  if (streamableMethod !== undefined) {
    const nextDepth = nextStreamableDepth(depth, value);
    const result = callToStreamable(streamableMethod, value);
    yield* normalizeAsyncValue(
      result, allowNestedAsyncStreamables, context, emitFlush, nextDepth);
    return;
  }

  // Handle arrays (which are also iterable, but check first for efficiency)
  if (ArrayIsArray(value)) {
    for (let i = 0; i < value.length; i++) {
      yield* normalizeAsyncValue(
        value[i], allowNestedAsyncStreamables, context, emitFlush, depth);
    }
    return;
  }

  // Handle async iterables (check before sync iterables since some objects
  // have both)
  if (isAsyncIterable(value)) {
    const iterable = yieldNormalizationAbortable(value, context);
    if (emitFlush) yield kFlushBatch;
    for await (const item of iterable) {
      yield* normalizeAsyncValue(
        item, allowNestedAsyncStreamables, context, emitFlush, depth);
      if (emitFlush) yield kFlushBatch;
    }
    return;
  }

  // Handle sync iterables
  if (isSyncIterable(value)) {
    for (const item of value) {
      yield* normalizeAsyncValue(
        item, allowNestedAsyncStreamables, context, emitFlush, depth);
    }
    return;
  }

  // Reject: no valid conversion
  throw new ERR_INVALID_ARG_TYPE(
    'value',
    ['string', 'ArrayBuffer', 'ArrayBufferView', 'Iterable', 'AsyncIterable',
     'toStreamable', 'toAsyncStreamable'],
    value,
  );
}

/**
 * Append the chunks of `value`, normalized as normalizeAsyncValue() does
 * (with nested async values allowed), to `batch`. The items of an array
 * that are strings or buffers (the common case) are appended synchronously,
 * and those of a sync iterable without an async generator each.
 * @param {Uint8Array[]} batch
 * @param {any} value
 * @returns {Promise<void>|undefined} A promise if the chunks are appended
 *   asynchronously; undefined if they have all been appended.
 */
function appendAsyncValueChunks(batch, value) {
  if (isPrimitiveChunk(value)) {
    batch[batch.length] = primitiveToUint8Array(value);
    return;
  }
  if (isPromise(value) ||
      getProtocolMethod(value, toAsyncStreamable) !== undefined ||
      getProtocolMethod(value, toStreamable) !== undefined ||
      isAsyncIterable(value) || !isSyncIterable(value)) {
    return appendAsyncItemChunks(batch, value);
  }
  if (ArrayIsArray(value)) {
    for (let i = 0; i < value.length; i++) {
      const item = value[i];
      if (!isPrimitiveChunk(item)) {
        return appendAsyncArrayChunks(batch, value, i, item);
      }
      batch[batch.length] = primitiveToUint8Array(item);
    }
    return;
  }
  return appendAsyncIterableChunks(batch, value);
}

// Normalize `item`, the value at `index` of `array`, and the values after it.
async function appendAsyncArrayChunks(batch, array, index, item) {
  await appendAsyncItemChunks(batch, item);
  for (let i = index + 1; i < array.length; i++) {
    const next = array[i];
    if (isPrimitiveChunk(next)) {
      batch[batch.length] = primitiveToUint8Array(next);
    } else {
      await appendAsyncItemChunks(batch, next);
    }
  }
}

async function appendAsyncIterableChunks(batch, iterable) {
  for (const item of iterable) {
    if (isPrimitiveChunk(item)) {
      batch[batch.length] = primitiveToUint8Array(item);
    } else {
      await appendAsyncItemChunks(batch, item);
    }
  }
}

async function appendAsyncItemChunks(batch, item) {
  for await (const chunk of normalizeAsyncValue(item)) {
    batch[batch.length] = chunk;
  }
}

/**
 * Normalize a value of an async source that is neither a Uint8Array nor a
 * Uint8Array[] batch, yielding batches of Uint8Array. Chunks are batched,
 * but whatever has been collected is yielded before waiting on async content
 * (such as a nested async iterable), so data is not held back until it ends.
 * @param {any} value
 * @param {object} context
 * @param {boolean} [allowNestedAsync] Whether nested async iterables and
 *   toAsyncStreamable are allowed (they are not in sync sources).
 * @yields {Uint8Array[]}
 */
async function* normalizeAsyncSourceValue(value, context,
                                          allowNestedAsync = true) {
  let batch = [];
  for await (const chunk of
    normalizeAsyncValue(value, allowNestedAsync, context, true)) {
    if (chunk === kFlushBatch) {
      if (batch.length > 0) {
        yield batch;
        batch = [];
      }
      continue;
    }
    batch[batch.length] = chunk;
    if (batch.length === FROM_BATCH_SIZE) {
      yield batch;
      batch = [];
    }
  }
  if (batch.length > 0) {
    yield batch;
  }
}

/**
 * Iterator normalizing an async iterable source into batches of Uint8Array.
 *
 * This is what an async generator looping over the source with for await
 * would do, written out by hand: the source is read for every batch, and an
 * async generator layer costs several promises and an async frame each
 * time. Values that are already batches or Uint8Arrays (the common case)
 * are handled with one promise per batch; any other value is normalized by
 * normalizeAsyncSourceValue(). As with an async generator:
 * - nothing happens until the first next();
 * - calls made while one is in progress are queued;
 * - an error from the source ends the iteration without closing the source,
 *   and an error normalizing a value closes the source first;
 * - return() closes the value being normalized and the source, propagating
 *   errors from closing them, and throw() closes them ignoring such errors.
 * Unlike an async generator, return() while a next() is pending does not
 * wait for it: see interrupt().
 * @param {AsyncIterable} source
 * @param {object} context
 * @returns {object} An object with next(), return() and throw().
 */
function createAsyncSourceNormalizer(source, context) {
  let state = kStart;
  // The source iterator, from yieldNormalizationAbortable(). Its return()
  // is an async function, so calling it cannot throw synchronously.
  let iterator;
  // The value being normalized: a sync iterator of the sub-batches of an
  // oversized batch, or a normalizeAsyncSourceValue() generator.
  let boundedBatches = null;
  let valueBatches = null;
  // Whether the source is read with kNextUncancellable: set by the
  // kNextUncancellable method, for callers that ignore a read pending when
  // they cancel the normalization. releasableReads: whether the caller
  // can cancel while a read is pending, so that a cancellation releases it
  // (pipeTo() without a signal cannot, and its reads skip that).
  // readReleased: whether a cancellation has released such a read (see
  // onUncancellableCancelled()).
  let uncancellable = false;
  let releasableReads = false;
  let readReleased = false;
  // Whether the source is read with kRead. A next() then has a promise of
  // its own (see doNext()), and these are its settling functions while it
  // is pending.
  let readable = false;
  let resolveRead = null;
  let rejectRead = null;
  // Whether return() has interrupted a pending next(): see interrupt().
  let interrupted = false;
  const { run, settled, flush } = createOperationQueue();

  function finish(result) {
    settled();
    return result;
  }

  function fail(error) {
    state = kDone;
    settled();
    throw error;
  }

  // Closing for a throw completion: wait, but ignore errors.
  function closeQuietly(it) {
    return PromisePrototypeThen(it.return(), undefined, () => {});
  }

  function onBodyError(error) {
    if (interrupted) return kPendingRead;
    // Like for await when its body throws: close the source, keep the error.
    valueBatches = null;
    boundedBatches = null;
    state = kDone;
    return PromisePrototypeThen(
      closeQuietly(iterator), () => fail(error));
  }

  function onSourceResult(result) {
    if (result.done) {
      state = kDone;
      return finish(new IterResult(true, undefined));
    }
    try {
      return handleValue(result.value, result);
    } catch (error) {
      return onBodyError(error);
    }
  }

  // `result` is the source's result for `value`. When the source is read
  // with kRead or kReadUncancellable, it is an IterResult of
  // yieldNormalizationAbortable(), passed on as it is for a batch passed on
  // unchanged.
  function handleValue(value, result) {
    if (isUint8ArrayBatch(value)) {
      if (value.length <= FROM_BATCH_SIZE) {
        if (value.length === 0) return pullSource();
        if (readable || uncancellable) {
          return finish(result);
        }
        return finish(new IterResult(false, value));
      }
      boundedBatches = yieldBoundedBatch(value);
      return pullValue();
    }
    if (isFixedUint8Array(value)) {
      return finish(new IterResult(false, [value]));
    }
    valueBatches = normalizeAsyncSourceValue(value, context);
    return pullValue();
  }

  function onValueResult(result) {
    if (interrupted) return kPendingRead;
    if (result.done) {
      valueBatches = null;
      return pullSource();
    }
    return finish(new IterResult(false, result.value));
  }

  // A kReadUncancellable result: handled as the result of the source's
  // next() is, in the same reaction.
  function onUncancellableResult(result) {
    let iterResult;
    try {
      iterResult = iterator[kToIterResult](result);
    } catch (error) {
      return fail(error);
    }
    return onSourceResult(iterResult);
  }

  function onUncancellableError(error) {
    iterator[kReadFailed]();
    return fail(error);
  }

  // The same, for a releasable read.
  function onReleasableResult(result) {
    if (readReleased) throw context.reason;
    context.resolve = null;
    return onUncancellableResult(result);
  }

  function onReleasableError(error) {
    if (readReleased) throw context.reason;
    context.resolve = null;
    return onUncancellableError(error);
  }

  // context.resolve while a releasable kNextUncancellable read is pending:
  // the caller ignores that read, so it is released rather than waited for.
  // The normalization ends, the source is closed at once, as for a
  // cancelled kRead (errors ignored), and the operations queued behind the
  // read, such as the return() that cancelled it, run now. The read settles
  // when the source's next() does, rejecting with the cancellation reason.
  function onUncancellableCancelled() {
    context.resolve = null;
    readReleased = true;
    state = kDone;
    markPromiseAsHandled(iterator.return());
    settled();
  }

  function readReleasable() {
    const cancelledBefore = context.cancelled;
    const read = iterator[kReadUncancellable]();
    if (!cancelledBefore) {
      // Cancelled while the source's next() was called, or later.
      if (context.cancelled) {
        onUncancellableCancelled();
      } else {
        context.resolve = onUncancellableCancelled;
      }
    }
    return PromisePrototypeThen(read, onReleasableResult, onReleasableError);
  }

  // The kRead handlers: the result is handled in the reaction to the
  // source's result, and settles the promise of next(). Once return() has
  // interrupted next(), they are ignored.
  function onRead(result) {
    if (resolveRead === null) return;
    let settledWith;
    try {
      settledWith = onSourceResult(result);
    } catch (error) {
      rejectNext(error);
      return;
    }
    continueNext(settledWith);
  }

  function onReadError(error) {
    if (rejectRead === null) return;
    state = kDone;
    settled();
    rejectNext(error);
  }

  // Settle the promise of next() with what the steps of reading a batch give:
  // a result; kPendingRead while a kRead is pending, which settles it in
  // turn; or a promise for either.
  function continueNext(settledWith) {
    if (resolveRead === null) return;
    // Results are IterResults; testing for one is cheaper than isPromise().
    if (settledWith instanceof IterResult) {
      const resolve = resolveRead;
      resolveRead = rejectRead = null;
      resolve(settledWith);
    } else if (settledWith !== kPendingRead) {
      PromisePrototypeThen(settledWith, continueNext, rejectNext);
    }
  }

  function rejectNext(error) {
    const reject = rejectRead;
    if (reject === null) return;
    resolveRead = rejectRead = null;
    reject(error);
  }

  // return() while a next() with a promise of its own is pending: as for a
  // pull() pipeline, the pending call and those queued after it report the
  // end at once, and the value being normalized and the source are closed
  // without waiting, errors closing them ignored. The normalization has been
  // cancelled, which releases a pending read of the source (see kRead), and
  // the later results of the steps of next() are ignored.
  function interrupt() {
    interrupted = true;
    state = kDone;
    const resolve = resolveRead;
    resolveRead = rejectRead = null;
    boundedBatches = null;
    const pending = valueBatches;
    valueBatches = null;
    if (pending !== null) markPromiseAsHandled(pending.return());
    markPromiseAsHandled(iterator.return());
    resolve(new IterResult(true, undefined));
    flush();
  }

  function pullSource() {
    if (uncancellable) {
      if (releasableReads) return readReleasable();
      return PromisePrototypeThen(iterator[kReadUncancellable](),
                                  onUncancellableResult, onUncancellableError);
    }
    if (readable) {
      // The read settles the promise of next(), which a cancellation
      // rejects, instead of a promise of its own and a reaction to it.
      iterator[kRead]();
      return kPendingRead;
    }
    return PromisePrototypeThen(iterator.next(), onSourceResult, fail);
  }

  function pullValue() {
    if (boundedBatches !== null) {
      const result = boundedBatches.next();
      if (!result.done) return finish(new IterResult(false, result.value));
      boundedBatches = null;
      return pullSource();
    }
    return PromisePrototypeThen(
      valueBatches.next(), onValueResult, onBodyError);
  }

  function doNext() {
    if (state === kDone) {
      return PromiseResolve(finish(new IterResult(true, undefined)));
    }
    if (state === kStart) {
      try {
        throwIfNormalizationCancelled(context);
        const iterable = yieldNormalizationAbortable(source, context);
        iterator = iterable[SymbolAsyncIterator]();
        if (iterator[kSetReadHandlers] !== undefined) {
          iterator[kSetReadHandlers](onRead, onReadError);
          readable = true;
        }
      } catch (error) {
        state = kDone;
        settled();
        return PromiseReject(error);
      }
      state = kActive;
    }
    if (readable && !uncancellable) {
      // A promise of its own for next(), which the steps of reading a batch
      // settle, so that return() can settle it at once.
      const promise = newPendingPromise();
      resolveRead = takeResolve();
      rejectRead = takeReject();
      let settledWith;
      try {
        settledWith = boundedBatches !== null || valueBatches !== null ?
          pullValue() : pullSource();
      } catch (error) {
        rejectNext(error);
        return promise;
      }
      continueNext(settledWith);
      return promise;
    }
    if (boundedBatches !== null || valueBatches !== null) {
      return PromiseResolve(pullValue());
    }
    return pullSource();
  }

  function doReturn(value) {
    const result = new IterResult(true, value);
    if (state !== kActive) {
      state = kDone;
      return PromiseResolve(finish(result));
    }
    state = kDone;
    boundedBatches = null;
    const pending = valueBatches;
    valueBatches = null;
    // Close the value being normalized, then the source. If closing the
    // value fails, the source is still closed and the error kept.
    let closed;
    if (pending === null) {
      closed = iterator.return();
    } else {
      closed = PromisePrototypeThen(
        pending.return(),
        () => iterator.return(),
        (error) => PromisePrototypeThen(closeQuietly(iterator), () => {
          throw error;
        }));
    }
    return PromisePrototypeThen(closed, () => finish(result), fail);
  }

  // Once the calls before it have settled, as the specification requires.
  function doThrow(error) {
    cancelNormalization(context, error, true);
    if (state !== kActive) {
      state = kDone;
      settled();
      return PromiseReject(error);
    }
    state = kDone;
    boundedBatches = null;
    const pending = valueBatches;
    valueBatches = null;
    const closed = pending === null ? closeQuietly(iterator) :
      PromisePrototypeThen(closeQuietly(pending), () => closeQuietly(iterator));
    return PromisePrototypeThen(closed, () => fail(error));
  }

  return ObjectSetPrototypeOf({
    next() { return run(doNext); },
    return(value) {
      if (resolveRead !== null) {
        interrupt();
        return PromiseResolve(new IterResult(true, value));
      }
      return run(doReturn, value);
    },
    throw(error) { return run(doThrow, error); },
    [kNextUncancellable](releasable = false) {
      uncancellable = true;
      releasableReads = releasable;
      return run(doNext);
    },
  }, null);
}

// A fresh pipe without a signal owns its reads. It can write a byte view
// immediately without a queue, a second iterator result or a singleton
// array. Keep the ordinary normalization for nested or oversized values.
class AsyncPipeSource {
  #source;

  constructor(source) {
    this.#source = source;
  }

  // A validated source can be a proxy around a public from() iterator.
  // Only pass the writer callbacks to a wrapper created here.
  static is(value) {
    return #source in value;
  }

  async pipeTo(writeBatch, writeSingle) {
    const iterator = this.#source[SymbolAsyncIterator]();
    const next = iterator.next;
    for (;;) {
      // A failed read ends the pipe without calling the source's return().
      const result = await FunctionPrototypeCall(next, iterator);
      validateNextResult(result);
      const done = result.done;
      const value = result.value;
      if (done) return;

      try {
        const single = ArrayIsArray(value) && value.length === 1;
        let chunk = single ? value[0] : value;
        let byteLength = fixedUint8ArrayLength(chunk);
        // A bare ByteInput needs conversion only. A non-byte singleton
        // still goes through the array's streamable protocols below.
        if (byteLength === -1 && !single && isPrimitiveChunk(value)) {
          chunk = primitiveToUint8Array(value);
          byteLength = TypedArrayPrototypeGetByteLength(chunk);
        }
        if (byteLength !== -1) {
          const pending = writeSingle(chunk, byteLength);
          if (pending !== undefined) {
            await pending;
            checkByteLength(chunk, byteLength);
          }
        } else if (!single && isUint8ArrayBatch(value)) {
          if (value.length === 0) continue;
          if (value.length <= FROM_BATCH_SIZE) {
            const pending = writeBatch(value);
            if (pending) await pending;
          } else {
            for (const batch of yieldBoundedBatch(value)) {
              const pending = writeBatch(batch);
              if (pending) await pending;
            }
          }
        } else {
          const context = createNormalizationContext();
          for await (const batch of normalizeAsyncSourceValue(value, context)) {
            const pending = writeBatch(batch);
            if (pending) await pending;
          }
        }
      } catch (error) {
        try {
          await iterator.return?.();
        } catch {
          // The error normalizing or writing the value takes precedence.
        }
        throw error;
      }
    }
  }
}
ObjectSetPrototypeOf(AsyncPipeSource.prototype, null);

// A value of a sync source that is not a Uint8Array or a Uint8Array[]
// batch, returned by SyncSourceReader to be normalized asynchronously.
function SyncSourceValue(value) {
  this.value = value;
}
SyncSourceValue.prototype = ObjectFreeze({ __proto__: null });

/**
 * Read a sync iterable source for from(): returns Uint8Array[] batches,
 * collecting single Uint8Arrays into batches of up to FROM_BATCH_SIZE
 * chunks, and a SyncSourceValue for any other value, after the chunks
 * collected before it.
 *
 * This is what a sync generator doing `for (const value of source)` would
 * yield, written out by hand, as it runs for every batch: next(), return()
 * and throw() behave as that generator's do. The source is closed, as
 * for...of closes it, when the reader is returned or thrown into while it
 * is reading the source, or when the normalization is found cancelled;
 * errors closing it are ignored for throw() and cancellation. An error from
 * the source's next() or [Symbol.iterator]() ends the reader without
 * closing the source.
 */
// %GeneratorPrototype%.next, taken before user code runs.
const GeneratorPrototypeNext =
  ObjectGetPrototypeOf(function*() {}).prototype.next;

// How a SyncSourceReader calls the next() of its source's iterator.
const kNextOwn = 1;
const kNextGenerator = 2;

// The states of a SyncSourceReader: not started, reading the source, done.
const kReaderStart = 0;
const kReaderActive = 1;
const kReaderDone = 2;

class SyncSourceReader {
  #source;
  #context;
  #iterator = null;
  #next = null;
  // kNextGenerator if the source's iterator is a generator whose next() is
  // %GeneratorPrototype%.next, which is then called as a constant; kNextOwn
  // if its next() is an own data property, which is then called as
  // `iterator.next()`; otherwise 0, and #next is called with
  // FunctionPrototypeCall(). Calls V8 can inline make reading single chunks
  // faster. (Generators of different generator functions don't share a map,
  // so for them `iterator.next()` would be a megamorphic load per chunk.)
  #direct = 0;
  #state = kReaderStart;
  // Single Uint8Arrays read and not yet returned.
  #batch = [];
  // A value to return on the next call, after the batch returned before it.
  #pending = undefined;
  // A batch larger than FROM_BATCH_SIZE being returned in slices, and the
  // offset of the next slice.
  #large = null;
  #offset = 0;

  constructor(source, context) {
    this.#source = source;
    this.#context = context;
  }

  next() {
    switch (this.#state) {
      case kReaderDone:
        return new IterResult(true, undefined);
      case kReaderStart:
        this.#start();
        break;
    }
    if (this.#pending !== undefined) {
      const value = this.#pending;
      this.#pending = undefined;
      return new IterResult(false, value);
    }
    if (this.#large !== null) return new IterResult(false, this.#nextSlice());
    // Read into locals: the loop runs for every chunk of the source.
    const iterator = this.#iterator;
    const next = this.#next;
    const direct = this.#direct;
    const context = this.#context;
    const batch = this.#batch;
    for (;;) {
      let value;
      try {
        const result = direct === kNextGenerator ?
          FunctionPrototypeCall(GeneratorPrototypeNext, iterator) :
          direct === kNextOwn ? iterator.next() :
            FunctionPrototypeCall(next, iterator);
        if ((typeof result !== 'object' && typeof result !== 'function') ||
            result === null) {
          throw new ERR_INVALID_RETURN_VALUE(
            'an object', 'iterator.next()', result);
        }
        if (result.done) {
          this.#state = kReaderDone;
          if (batch.length > 0) {
            return new IterResult(false, this.#takeBatch());
          }
          return new IterResult(true, undefined);
        }
        value = result.value;
      } catch (error) {
        this.#state = kReaderDone;
        throw error;
      }
      if (context?.cancelled) {
        this.#close(true);
        throw context.reason;
      }
      // Fast path 1: value is a single Uint8Array (very common). Checking
      // ArrayIsArray() first keeps batches from paying for
      // isFixedUint8Array().
      const isArray = ArrayIsArray(value);
      if (!isArray && isFixedUint8Array(value)) {
        batch[batch.length] = value;
        if (batch.length === FROM_BATCH_SIZE) {
          return new IterResult(false, this.#takeBatch());
        }
        continue;
      }
      // Fast path 2: value is already a Uint8Array[] batch
      if (isArray && isUint8ArrayBatch(value)) {
        if (value.length === 0) {
          if (batch.length > 0) {
            return new IterResult(false, this.#takeBatch());
          }
          continue;
        }
        let ready = value;
        if (value.length > FROM_BATCH_SIZE) {
          this.#large = value;
          this.#offset = 0;
          ready = undefined;
        }
        // Flush any accumulated batch first
        if (batch.length > 0) {
          this.#pending = ready;
          return new IterResult(false, this.#takeBatch());
        }
        return new IterResult(false, ready ?? this.#nextSlice());
      }
      // Slow path: flush, then have the value normalized
      const sourceValue = new SyncSourceValue(value);
      if (batch.length > 0) {
        this.#pending = sourceValue;
        return new IterResult(false, this.#takeBatch());
      }
      return new IterResult(false, sourceValue);
    }
  }

  return() {
    const state = this.#state;
    this.#state = kReaderDone;
    this.#pending = undefined;
    this.#large = null;
    if (state === kReaderActive) this.#close(false);
    return new IterResult(true, undefined);
  }

  throw(error) {
    const state = this.#state;
    this.#state = kReaderDone;
    this.#pending = undefined;
    this.#large = null;
    if (state === kReaderActive) this.#close(true);
    throw error;
  }

  #start() {
    this.#state = kReaderActive;
    try {
      throwIfNormalizationCancelled(this.#context);
      const source = this.#source;
      if (!isSyncIterable(source)) {
        throw new ERR_INVALID_ARG_TYPE(
          'source', ['Iterable', 'AsyncIterable'], source);
      }
      const iterator = source[SymbolIterator]();
      const next = iterator.next;
      this.#iterator = iterator;
      this.#next = next;
      if (isGeneratorObject(iterator) && next === GeneratorPrototypeNext) {
        this.#direct = kNextGenerator;
      } else if (typeof iterator === 'object' && iterator !== null) {
        const descriptor = ObjectGetOwnPropertyDescriptor(iterator, 'next');
        if (descriptor !== undefined && descriptor.value === next) {
          this.#direct = kNextOwn;
        }
      }
    } catch (error) {
      this.#state = kReaderDone;
      throw error;
    }
  }

  #takeBatch() {
    const batch = this.#batch;
    this.#batch = [];
    return batch;
  }

  #nextSlice() {
    const large = this.#large;
    const offset = this.#offset;
    this.#offset = offset + FROM_BATCH_SIZE;
    if (this.#offset >= large.length) this.#large = null;
    return ArrayPrototypeSlice(large, offset, offset + FROM_BATCH_SIZE);
  }

  // Close the source as for...of does: errors are ignored if `quiet` (an
  // error is being thrown), and otherwise thrown, as is a result of
  // return() that is not an object.
  #close(quiet) {
    this.#state = kReaderDone;
    const iterator = this.#iterator;
    let result;
    try {
      const returnMethod = iterator.return;
      if (returnMethod === undefined || returnMethod === null) return;
      result = FunctionPrototypeCall(returnMethod, iterator);
    } catch (error) {
      if (quiet) return;
      throw error;
    }
    if (!quiet &&
        ((typeof result !== 'object' && typeof result !== 'function') ||
         result === null)) {
      throw new ERR_INVALID_RETURN_VALUE(
        'an object', 'iterator.return()', result);
    }
  }
}

/**
 * Iterator normalizing a sync iterable source for from() into batches of
 * Uint8Array, without an async generator layer for every batch (see
 * createAsyncSourceNormalizer()).
 *
 * The source is read by a SyncSourceReader, which reads and closes it as
 * for...of does, and this iterator only adds the asynchronous normalization
 * of values that need it. Operations on the reader mirror those on the
 * async generator this replaces: return() and throw() are passed to it,
 * after closing the value being normalized, and an error normalizing a
 * value is thrown into it, so that the source is closed as for an error in
 * the body of a for...of loop. As for the async source normalizer, return()
 * while a next() is pending does not wait for it: see interrupt().
 * @param {Iterable} source
 * @param {object} context
 * @returns {object} An object with next(), return() and throw().
 */
function createSyncSourceNormalizer(source, context) {
  const reader = new SyncSourceReader(source, context);
  let done = false;
  // A normalizeAsyncSourceValue() generator for the value being normalized.
  let valueBatches = null;
  // The settling functions of the promise of a next() that is pending, as
  // a value is normalized asynchronously.
  let resolveNext = null;
  let rejectNext = null;
  // Whether return() has interrupted a pending next(): see interrupt().
  let interrupted = false;
  const { run, settled, idle, flush } = createOperationQueue();

  // Results are often produced synchronously. Once one is, the next call
  // runs at once, as for the async source normalizer; calls queued while
  // an operation was in progress run a microtask later. (An async generator
  // would stay busy until the tick after a yield, and queue a call made
  // synchronously after one: that costs a microtask per batch.)
  function finish(result) {
    settled();
    return result;
  }

  function fail(error) {
    done = true;
    settled();
    throw error;
  }

  // Throw `error` into the reader, closing the source as for...of does when
  // its body throws: errors from closing it are ignored.
  function throwIntoReader(error) {
    try {
      reader.throw(error);
    } catch {
      // The reader rethrows `error`.
    }
  }

  function onValueResult(result) {
    if (interrupted) return;
    if (result.done) {
      valueBatches = null;
      return produce();
    }
    return finish(new IterResult(false, result.value));
  }

  function onValueError(error) {
    if (interrupted) return;
    valueBatches = null;
    throwIntoReader(error);
    return fail(error);
  }

  // Produce the next result: an IterResult, or a promise for one when a
  // value is normalized asynchronously. Throws, after settling, on error.
  function produce() {
    if (valueBatches !== null) {
      return PromisePrototypeThen(
        valueBatches.next(), onValueResult, onValueError);
    }
    let result;
    try {
      result = reader.next();
    } catch (error) {
      return fail(error);
    }
    if (result.done) {
      done = true;
      return finish(new IterResult(true, undefined));
    }
    const value = result.value;
    if (ArrayIsArray(value)) return finish(new IterResult(false, value));
    valueBatches = normalizeAsyncSourceValue(value.value, context, false);
    return PromisePrototypeThen(
      valueBatches.next(), onValueResult, onValueError);
  }

  function doNext() {
    if (done) return PromiseResolve(finish(new IterResult(true, undefined)));
    let produced;
    try {
      produced = produce();
    } catch (error) {
      return PromiseReject(error);
    }
    // produce() gives a promise when, and only when, a value is being
    // normalized asynchronously: a promise of its own then, so that return()
    // can settle it at once.
    if (valueBatches === null) return PromiseResolve(produced);
    const promise = newPendingPromise();
    resolveNext = takeResolve();
    rejectNext = takeReject();
    PromisePrototypeThen(produced, onNextResult, onNextError);
    return promise;
  }

  function onNextResult(result) {
    const resolve = resolveNext;
    if (resolve === null) return;  // Interrupted.
    resolveNext = rejectNext = null;
    resolve(result);
  }

  function onNextError(error) {
    const reject = rejectNext;
    if (reject === null) return;  // Interrupted.
    resolveNext = rejectNext = null;
    reject(error);
  }

  // return() while a next() is pending: as for a pull() pipeline, the
  // pending call and those queued after it report the end at once, and the
  // value being normalized and the source are closed without waiting,
  // errors closing them ignored. The normalization has been cancelled, and
  // the later results of normalizing the value are ignored.
  function interrupt() {
    interrupted = true;
    done = true;
    const resolve = resolveNext;
    resolveNext = rejectNext = null;
    const pending = valueBatches;
    valueBatches = null;
    if (pending !== null) markPromiseAsHandled(pending.return());
    try {
      reader.return();
    } catch {
      // Ignored, see above.
    }
    resolve(new IterResult(true, undefined));
    flush();
  }

  function doReturn(value) {
    const result = new IterResult(true, value);
    if (done) return PromiseResolve(finish(result));
    done = true;
    const pending = valueBatches;
    valueBatches = null;
    if (pending === null) {
      try {
        reader.return();
      } catch (error) {
        settled();
        return PromiseReject(error);
      }
      return PromiseResolve(finish(result));
    }
    // Close the value being normalized, then the source. If closing the
    // value fails, the source is still closed and the error kept.
    return PromisePrototypeThen(pending.return(), () => {
      try {
        reader.return();
      } catch (error) {
        return fail(error);
      }
      return finish(result);
    }, (error) => {
      throwIntoReader(error);
      return fail(error);
    });
  }

  // Once the calls before it have settled, as the specification requires.
  function doThrow(error) {
    cancelNormalization(context, error, true);
    if (done) {
      settled();
      return PromiseReject(error);
    }
    done = true;
    const pending = valueBatches;
    valueBatches = null;
    if (pending === null) {
      throwIntoReader(error);
      settled();
      return PromiseReject(error);
    }
    return PromisePrototypeThen(
      PromisePrototypeThen(pending.return(), undefined, () => {}),
      () => {
        throwIntoReader(error);
        return fail(error);
      });
  }

  // Read the next batch like next() but synchronously, when it is read
  // synchronously from the source and no operation is running or queued:
  // returns the batch, or null when done. Returns undefined, having started
  // nothing but the normalization of a value, when next() must be used.
  // Throws on error, like next() rejects.
  function nextSyncBatch() {
    if (!idle() || valueBatches !== null) return undefined;
    if (done) return null;
    let result;
    try {
      result = reader.next();
    } catch (error) {
      done = true;
      throw error;
    }
    if (result.done) {
      done = true;
      return null;
    }
    const value = result.value;
    if (ArrayIsArray(value)) return value;
    valueBatches = normalizeAsyncSourceValue(value.value, context, false);
    return undefined;
  }

  return ObjectSetPrototypeOf({
    next() { return run(doNext); },
    return(value) {
      if (resolveNext !== null) {
        interrupt();
        return PromiseResolve(new IterResult(true, value));
      }
      return run(doReturn, value);
    },
    throw(error) { return run(doThrow, error); },
    [kNextSyncBatch]: nextSyncBatch,
  }, null);
}

async function* normalizeAsyncStreamableResult(result, context, depth) {
  const resolved = await waitForNormalization(result, context);
  const source = resolved?.[kValidatedSource] ?
    resolved : fromWithDepth(resolved, depth);
  yield* yieldNormalizationAbortable(source, context);
}

// =============================================================================
// Public API: from() and fromSync()
// =============================================================================

/**
 * The sync iterator of a SyncBatchSource: what a sync generator yielding
 * the batches of a BatchIterator would give, written out by hand.
 */
class SyncBatchIterator {
  #batch;
  #index = 0;

  constructor(batch) {
    this.#batch = batch;
  }

  next() {
    const batch = this.#batch;
    const index = this.#index;
    if (index >= batch.length) {
      this.#index = batch.length;
      return new IterResult(true, undefined);
    }
    if (index === 0 && batch.length <= FROM_BATCH_SIZE) {
      this.#index = batch.length;
      return new IterResult(false, batch);
    }
    this.#index = index + FROM_BATCH_SIZE;
    return new IterResult(
      false, ArrayPrototypeSlice(batch, index, index + FROM_BATCH_SIZE));
  }

  return(value) {
    this.#index = this.#batch.length;
    return new IterResult(true, value);
  }

  throw(error) {
    this.#index = this.#batch.length;
    throw error;
  }

  [SymbolIterator]() {
    return this;
  }
}
ObjectSetPrototypeOf(SyncBatchIterator.prototype, null);

/**
 * A sync iterable yielding the chunks of `batch`, a Uint8Array[], in
 * batches of at most FROM_BATCH_SIZE chunks, for fromSync() of values that
 * need no normalization: the sync counterpart of BatchSource.
 */
class SyncBatchSource {
  #batch;

  constructor(batch) {
    this.#batch = batch;
  }

  [SymbolIterator]() {
    return new SyncBatchIterator(this.#batch);
  }
}
ObjectSetPrototypeOf(SyncBatchSource.prototype, null);

/**
 * The sync iterator of a SyncSource: what a sync generator normalizing the
 * source with for...of would yield, written out by hand. The source is read by a SyncSourceReader, which
 * collects single chunks into batches and closes the source as for...of
 * does; other values are normalized with normalizeSyncValue(), and their
 * chunks returned in batches of up to FROM_BATCH_SIZE. An error normalizing
 * a value is thrown into the reader, which closes the source, as for an
 * error in the body of a for...of loop.
 */
class SyncSourceIterator {
  #reader;
  // The normalizeSyncValue() generator of the value being normalized.
  #valueChunks = null;

  constructor(source) {
    this.#reader = new SyncSourceReader(source, undefined);
  }

  next() {
    if (this.#valueChunks !== null) {
      const batch = this.#readValue();
      if (batch !== null) return new IterResult(false, batch);
    }
    for (;;) {
      const result = this.#reader.next();
      if (result.done) return result;
      const value = result.value;
      if (ArrayIsArray(value)) return result;
      this.#valueChunks = normalizeSyncValue(value.value);
      const batch = this.#readValue();
      if (batch !== null) return new IterResult(false, batch);
    }
  }

  // The next batch of the chunks of the value being normalized, or null
  // once there are no more.
  #readValue() {
    const batch = [];
    try {
      for (;;) {
        const result = this.#valueChunks.next();
        if (result.done) {
          this.#valueChunks = null;
          break;
        }
        batch[batch.length] = result.value;
        if (batch.length === FROM_BATCH_SIZE) return batch;
      }
    } catch (error) {
      this.#valueChunks = null;
      this.#reader.throw(error);
    }
    return batch.length > 0 ? batch : null;
  }

  return(value) {
    const valueChunks = this.#valueChunks;
    this.#valueChunks = null;
    if (valueChunks !== null) {
      try {
        valueChunks.return();
      } catch (error) {
        this.#reader.throw(error);
      }
    }
    this.#reader.return();
    return new IterResult(true, value);
  }

  throw(error) {
    const valueChunks = this.#valueChunks;
    this.#valueChunks = null;
    if (valueChunks !== null) {
      try {
        valueChunks.return();
      } catch {
        // The error thrown in takes precedence.
      }
    }
    this.#reader.throw(error);
  }

  [SymbolIterator]() {
    return this;
  }
}
ObjectSetPrototypeOf(SyncSourceIterator.prototype, null);

/**
 * A sync iterable normalizing a sync iterable source for fromSync() into
 * batches of Uint8Array, without generators.
 */
class SyncSource {
  #source;

  constructor(source) {
    this.#source = source;
  }

  [SymbolIterator]() {
    return new SyncSourceIterator(this.#source);
  }
}
ObjectSetPrototypeOf(SyncSource.prototype, null);

/**
 * Create a SyncByteStreamReadable from a ByteInput or SyncStreamable.
 * @param {string|ArrayBuffer|ArrayBufferView|Iterable} input
 * @returns {Iterable<Uint8Array[]>}
 */
function fromSync(input) {
  return fromSyncWithDepth(input, 0);
}

/**
 * fromSync() of a value obtained by `depth` toStreamable conversions.
 * @param {any} input
 * @param {number} depth
 * @returns {Iterable<Uint8Array[]>}
 */
function fromSyncWithDepth(input, depth) {
  if (input == null) {
    throw new ERR_INVALID_ARG_TYPE('input', 'a non-null value', input);
  }

  // Check for primitives first (ByteInput)
  if (isPrimitiveChunk(input)) {
    return new SyncBatchSource([primitiveToUint8Array(input)]);
  }

  // Check toStreamable protocol (takes precedence over iteration protocols).
  const streamableMethod = getProtocolMethod(input, toStreamable);
  if (streamableMethod !== undefined) {
    const nextDepth = nextStreamableDepth(depth, input);
    return fromSyncWithDepth(
      callToStreamable(streamableMethod, input), nextDepth);
  }

  // Fast path: Uint8Array[] - yield in bounded sub-batches.
  // Yielding the entire array as one batch forces downstream transforms
  // to process all data at once, causing peak memory proportional to total
  // data volume. Sub-batching keeps peak memory bounded while preserving
  // the throughput benefit of batched processing.
  if (ArrayIsArray(input)) {
    // An empty array yields nothing.
    if (input.length === 0) return new SyncBatchSource(input);
    // Check if it's an array of Uint8Array (common case)
    if (isFixedUint8Array(input[0])) {
      const allUint8 = ArrayPrototypeEvery(input, isFixedUint8Array);
      if (allUint8) return new SyncBatchSource(input);
    }
  }

  const isIterable = isSyncIterable(input);

  // Reject explicit async-only inputs
  if (!isIterable && isAsyncIterable(input)) {
    throw new ERR_INVALID_ARG_TYPE(
      'input',
      'a synchronous input, not an async iterable',
      input,
    );
  }
  if (!isIterable &&
      typeof input === 'object' &&
      input !== null &&
      typeof input.then === 'function') {
    throw new ERR_INVALID_ARG_TYPE(
      'input',
      'a synchronous input, not a promise',
      input,
    );
  }

  // Must be a SyncStreamable
  if (!isIterable) {
    throw new ERR_INVALID_ARG_TYPE(
      'input',
      ['string', 'ArrayBuffer', 'ArrayBufferView', 'Iterable', 'toStreamable'],
      input,
    );
  }

  return new SyncSource(input);
}

// BatchSource and BatchIterator are classes, rather than object literals
// with a null prototype, which V8 creates in dictionary mode: from() of a
// value is often called once per stream. Their prototypes do not inherit
// from Object.prototype either.
class BatchIterator {
  #batch;
  #index = 0;

  constructor(batch) {
    this.#batch = batch;
  }

  // The next batch, or null once done.
  #nextBatch() {
    const batch = this.#batch;
    const index = this.#index;
    if (index >= batch.length) {
      this.#index = batch.length;
      return null;
    }
    if (index === 0 && batch.length <= FROM_BATCH_SIZE) {
      this.#index = batch.length;
      return batch;
    }
    this.#index = index + FROM_BATCH_SIZE;
    return ArrayPrototypeSlice(batch, index, index + FROM_BATCH_SIZE);
  }

  next() {
    const value = this.#nextBatch();
    return PromiseResolve(value === null ?
      new IterResult(true, undefined) : new IterResult(false, value));
  }

  return(value) {
    this.#index = this.#batch.length;
    return PromiseResolve(new IterResult(true, value));
  }

  throw(error) {
    this.#index = this.#batch.length;
    return PromiseReject(error);
  }

  [SymbolAsyncIterator]() {
    return this;
  }
}
ObjectSetPrototypeOf(BatchIterator.prototype, null);

class BatchSource {
  #batch;

  constructor(batch) {
    this.#batch = batch;
  }

  [SymbolAsyncIterator]() {
    return new BatchIterator(this.#batch);
  }
}
BatchSource.prototype[kValidatedSource] = true;
ObjectSetPrototypeOf(BatchSource.prototype, null);

/**
 * An async iterable yielding the chunks of `batch`, a Uint8Array[], in
 * batches of at most FROM_BATCH_SIZE chunks, for from() of values that need
 * no normalization. Each iterator does what an async generator yielding the
 * batches would, without the generator object and the promises and frames
 * of resuming it: next() gives the batches, then done; return() and throw()
 * end the iteration, throw() rejecting with its argument.
 * @param {Uint8Array[]} batch
 * @returns {AsyncIterable<Uint8Array[]>}
 */
function createBatchSource(batch) {
  return new BatchSource(batch);
}

/**
 * Create a ByteStreamReadable from a ByteInput or Streamable.
 * @param {string|ArrayBuffer|ArrayBufferView|Iterable|AsyncIterable} input
 * @returns {AsyncIterable<Uint8Array[]>}
 */
function from(input) {
  return fromWithDepth(input, 0);
}

// Like from(), but pipeTo() can consume an async iterable directly. Sources
// previously returned by from() may already have pending reads, so they
// keep their normal iterator queue.
function fromForPipe(input) {
  return fromWithDepth(input, 0, true);
}

/**
 * from() of a value obtained by `depth` toStreamable or toAsyncStreamable
 * conversions.
 * @param {any} input
 * @param {number} depth
 * @param {boolean} [forPipe] Allow pipeTo() to consume an async iterable directly.
 * @returns {AsyncIterable<Uint8Array[]>|AsyncPipeSource}
 */
function fromWithDepth(input, depth, forPipe = false) {
  if (input == null) {
    throw new ERR_INVALID_ARG_TYPE('input', 'a non-null value', input);
  }

  // Check for primitives first (ByteInput)
  if (isPrimitiveChunk(input)) {
    return createBatchSource([primitiveToUint8Array(input)]);
  }

  // Check toAsyncStreamable protocol (takes precedence over toStreamable and
  // iteration protocols)
  const asyncStreamableMethod = getProtocolMethod(input, toAsyncStreamable);
  if (asyncStreamableMethod !== undefined) {
    const nextDepth = nextStreamableDepth(depth, input);
    let result = FunctionPrototypeCall(asyncStreamableMethod, input);
    if (isPromise(result)) {
      result = PromisePrototypeThen(result, undefined, undefined);
      markPromiseAsHandled(result);
    }
    // Synchronous validated source (e.g. Readable batched iterator)
    if (result?.[kValidatedSource]) {
      return result;
    }
    return createNormalizationSource(
      (context) => normalizeAsyncStreamableResult(result, context, nextDepth));
  }

  // Check toStreamable protocol (takes precedence over iteration protocols)
  const streamableMethod = getProtocolMethod(input, toStreamable);
  if (streamableMethod !== undefined) {
    const nextDepth = nextStreamableDepth(depth, input);
    return fromWithDepth(
      callToStreamable(streamableMethod, input), nextDepth);
  }

  // Fast path: validated source already yields valid Uint8Array[] batches
  if (input[kValidatedSource]) {
    return input;
  }

  // Fast path: Uint8Array[] - yield in bounded sub-batches.
  // Yielding the entire array as one batch forces downstream transforms
  // to process all data at once, causing peak memory proportional to total
  // data volume. Sub-batching keeps peak memory bounded while preserving
  // the throughput benefit of batched processing.
  if (ArrayIsArray(input)) {
    if (input.length === 0) {
      return createBatchSource(input);
    }
    if (isFixedUint8Array(input[0])) {
      const allUint8 = ArrayPrototypeEvery(input, isFixedUint8Array);
      if (allUint8) {
        return createBatchSource(input);
      }
    }
  }

  // Must be a Streamable (sync or async iterable)
  if (!isSyncIterable(input) && !isAsyncIterable(input)) {
    throw new ERR_INVALID_ARG_TYPE(
      'input',
      ['string', 'ArrayBuffer', 'ArrayBufferView', 'Iterable',
       'AsyncIterable', 'toStreamable', 'toAsyncStreamable'],
      input,
    );
  }

  // Prefer async iteration if available.
  if (isAsyncIterable(input)) {
    if (forPipe) return new AsyncPipeSource(input);
    return createNormalizationIterator(
      (context) => createAsyncSourceNormalizer(input, context));
  }
  return createNormalizationIterator(
    (context) => createSyncSourceNormalizer(input, context));
}

// =============================================================================
// Exports
// =============================================================================

module.exports = {
  AsyncPipeSource,
  appendAsyncValueChunks,
  appendSyncValueChunks,
  arrayBufferViewToUint8Array,
  from,
  fromForPipe,
  fromSync,
  isAsyncIterable,
  isPrimitiveChunk,
  isSyncIterable,
  isUint8ArrayBatch,
  kNextSyncBatch,
  kNextUncancellable,
  normalizeAsyncValue,
  normalizeSyncValue,
  primitiveToUint8Array,
};
