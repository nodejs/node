'use strict';

// New Streams API - Consumers & Utilities
//
// bytes(), text(), arrayBuffer() - collect entire stream
// dump() - consume entire stream, retaining nothing
// tap(), tapSync() - observe without modifying
// merge() - temporal combining of sources
// ondrain() - backpressure drain utility

const {
  ArrayBufferIsView,
  ArrayBufferPrototypeGetByteLength,
  ArrayBufferPrototypeSlice,
  ArrayPrototypeMap,
  ArrayPrototypePush,
  ArrayPrototypeSlice,
  FunctionPrototypeCall,
  ObjectFreeze,
  ObjectSetPrototypeOf,
  Promise,
  PromisePrototypeThen,
  PromiseReject,
  PromiseResolve,
  SafePromiseAllReturnVoid,
  SafeSet,
  SuppressedError,
  Symbol,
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
  codes: {
    ERR_INVALID_ARG_VALUE,
    ERR_OUT_OF_RANGE,
  },
} = require('internal/errors');
const { TextDecoder } = require('internal/encoding');
const { RingBuffer } = require('internal/streams/iter/ringbuffer');
const {
  validateFunction,
} = require('internal/validators');

const {
  markPromiseAsHandled,
} = internalBinding('util');

const {
  from,
  fromSync,
  isAsyncIterable,
  isSyncIterable,
  kNextUncancellable,
} = require('internal/streams/iter/from');

const {
  IterResult,
  PendingRequest,
  kResolvedPromise,
  concatBytes,
  createAbortedIterable,
  getProtocolMethod,
  newPendingPromise,
  raceSignal,
  recordChunk,
  takeReject,
  takeResolve,
  validateRecordedChunks,
  yieldAbortable,
} = require('internal/streams/iter/utils');

const {
  drainableProtocol,
  toAsyncStreamable,
  toStreamable,
} = require('internal/streams/iter/types');
const {
  converters,
} = require('internal/streams/iter/webidl');

const {
  isAnyArrayBuffer,
  isSharedArrayBuffer,
} = require('internal/util/types');

// =============================================================================
// Type Guards
// =============================================================================

function isMergeOptions(value) {
  return (
    value !== null &&
    typeof value === 'object' &&
    !ArrayBufferIsView(value) &&
    typeof value[toStreamable] !== 'function' &&
    typeof value[toAsyncStreamable] !== 'function' &&
    !isAsyncIterable(value) &&
    !isSyncIterable(value) &&
    !isAnyArrayBuffer(value)
  );
}

// =============================================================================
// Shared chunk collection helpers
// =============================================================================

/**
 * Collect chunks from a sync source into an array.
 * @param {Iterable<Uint8Array[]>} source
 * @param {number} [limit]
 * @returns {Uint8Array[]}
 */
function collectSync(source, limit) {
  // Normalize source via fromSync() - accepts strings, ArrayBuffers, protocols, etc.
  const normalized = fromSync(source);
  const chunks = [];
  const byteLengths = [];
  let totalBytes = 0;

  for (const batch of normalized) {
    for (let i = 0; i < batch.length; i++) {
      totalBytes += recordChunk(chunks, byteLengths, batch[i]);
      if (limit !== undefined && totalBytes > limit) {
        throw new ERR_OUT_OF_RANGE('totalBytes', `<= ${limit}`, totalBytes);
      }
    }
  }

  return validateRecordedChunks(chunks, byteLengths);
}

/**
 * Collect chunks from an async or sync source into an array.
 * @param {AsyncIterable<Uint8Array[]>|Iterable<Uint8Array[]>} source
 * @param {AbortSignal} [signal]
 * @param {number} [limit]
 * @returns {Promise<Uint8Array[]>}
 */
async function collectAsync(source, signal, limit) {
  throwIfAborted(signal);

  // Normalize source via from() - accepts strings, ArrayBuffers, protocols, etc.
  const normalized = from(source);
  const chunks = [];
  const byteLengths = [];

  // Fast path: no signal and no limit
  if (!signal && limit === undefined) {
    for await (const batch of normalized) {
      for (let i = 0; i < batch.length; i++) {
        recordChunk(chunks, byteLengths, batch[i]);
      }
    }
    return validateRecordedChunks(chunks, byteLengths);
  }

  // Slow path: with signal or limit byteLengths
  let totalBytes = 0;
  function recordBatch(batch) {
    for (let i = 0; i < batch.length; i++) {
      totalBytes += recordChunk(chunks, byteLengths, batch[i]);
      if (limit !== undefined && totalBytes > limit) {
        throw new ERR_OUT_OF_RANGE('totalBytes', `<= ${limit}`, totalBytes);
      }
    }
  }

  if (!signal) {
    for await (const batch of normalized) recordBatch(batch);
    return validateRecordedChunks(chunks, byteLengths);
  }

  // Read as for await...of does, stopping once the signal aborts; see
  // raceSignal().
  // A from() source is read with kNextUncancellable: on an abort,
  // raceSignal() rejects and closes the source at once, and a read still
  // pending is ignored.
  const state = { __proto__: null, aborted: false };
  async function consume(iterator) {
    const uncancellable = iterator[kNextUncancellable] !== undefined;
    for (;;) {
      const result = await (uncancellable ?
        iterator[kNextUncancellable](true) : iterator.next());
      if (result.done || state.aborted) return;
      try {
        recordBatch(result.value);
      } catch (error) {
        // As for await closes the source when its body throws, ignoring
        // errors from closing it.
        try {
          await iterator.return?.();
        } catch {
          // The error recording the batch is thrown.
        }
        throw error;
      }
    }
  }
  await raceSignal(normalized[SymbolAsyncIterator](), signal, state, consume);
  return validateRecordedChunks(chunks, byteLengths);
}

/**
 * Convert a Uint8Array to its backing ArrayBuffer, slicing if necessary.
 * @param {Uint8Array} data
 * @returns {ArrayBuffer}
 */
function toArrayBuffer(data) {
  const byteOffset = TypedArrayPrototypeGetByteOffset(data);
  const byteLength = TypedArrayPrototypeGetByteLength(data);
  const buffer = TypedArrayPrototypeGetBuffer(data);
  if (isSharedArrayBuffer(buffer)) {
    const copy = new Uint8Array(byteLength);
    TypedArrayPrototypeSet(copy, data);
    return TypedArrayPrototypeGetBuffer(copy);
  }
  if (byteOffset === 0 &&
      byteLength === ArrayBufferPrototypeGetByteLength(buffer)) {
    return buffer;
  }
  return ArrayBufferPrototypeSlice(buffer, byteOffset,
                                   byteOffset + byteLength);
}

// =============================================================================
// Sync Consumers
// =============================================================================

const kNullPrototype = { __proto__: null };

/**
 * Collect all bytes from a sync source.
 * @param {Iterable<Uint8Array[]>} source
 * @param {{ limit?: number }} [options]
 * @returns {Uint8Array}
 */
function bytesSync(source, options = kNullPrototype) {
  options = converters.ConsumeSyncOptions(options, {
    __proto__: null,
    context: 'options',
  });
  return concatBytes(collectSync(source, options.limit));
}

/**
 * Collect and decode text from a sync source.
 * @param {Iterable<Uint8Array[]>} source
 * @param {{ encoding?: string, limit?: number }} [options]
 * @returns {string}
 */
function textSync(source, options = kNullPrototype) {
  options = converters.TextConsumeSyncOptions(options, {
    __proto__: null,
    context: 'options',
  });
  try {
    new TextDecoder(options.encoding);
  } catch {
    throw new ERR_INVALID_ARG_VALUE.RangeError(
      'options.encoding', options.encoding);
  }
  const data = concatBytes(collectSync(source, options.limit));
  const decoder = new TextDecoder(options.encoding, {
    __proto__: null,
    fatal: true,
  });
  return decoder.decode(data);
}

/**
 * Collect bytes as ArrayBuffer from a sync source.
 * @param {Iterable<Uint8Array[]>} source
 * @param {{ limit?: number }} [options]
 * @returns {ArrayBuffer}
 */
function arrayBufferSync(source, options = kNullPrototype) {
  options = converters.ConsumeSyncOptions(options, {
    __proto__: null,
    context: 'options',
  });
  return toArrayBuffer(concatBytes(collectSync(source, options.limit)));
}

/**
 * Collect all chunks as an array from a sync source.
 * @param {Iterable<Uint8Array[]>} source
 * @param {{ limit?: number }} [options]
 * @returns {Uint8Array[]}
 */
function arraySync(source, options = kNullPrototype) {
  options = converters.ConsumeSyncOptions(options, {
    __proto__: null,
    context: 'options',
  });
  return collectSync(source, options.limit);
}

/**
 * Read a sync source to completion, discarding every chunk.
 * @param {Iterable<Uint8Array[]>} source
 * @param {{ limit?: number }} [options]
 * @returns {undefined}
 */
function dumpSync(source, options = kNullPrototype) {
  options = converters.ConsumeSyncOptions(options, {
    __proto__: null,
    context: 'options',
  });

  const limit = options.limit;
  const normalized = fromSync(source);
  let totalBytes = 0;

  for (const batch of normalized) {
    // With no limit, just iterate through the stream completely.
    if (limit === undefined) continue;
    // Otherwise, calculate totalBytes and track the limit.
    for (let i = 0; i < batch.length; i++) {
      totalBytes += TypedArrayPrototypeGetByteLength(batch[i]);
      if (totalBytes > limit) {
        throw new ERR_OUT_OF_RANGE('totalBytes', `<= ${limit}`, totalBytes);
      }
    }
  }
}

// =============================================================================
// Async Consumers
// =============================================================================

/**
 * Collect all bytes from an async or sync source.
 * @param {AsyncIterable<Uint8Array[]>|Iterable<Uint8Array[]>} source
 * @param {{ signal?: AbortSignal, limit?: number }} [options]
 * @returns {Promise<Uint8Array>}
 */
async function bytes(source, options = kNullPrototype) {
  options = converters.ConsumeOptions(options, {
    __proto__: null,
    context: 'options',
  });
  const chunks = await collectAsync(source, options.signal, options.limit);
  return concatBytes(chunks);
}

/**
 * Collect and decode text from an async or sync source.
 * @param {AsyncIterable<Uint8Array[]>|Iterable<Uint8Array[]>} source
 * @param {{ encoding?: string, signal?: AbortSignal, limit?: number }} [options]
 * @returns {Promise<string>}
 */
async function text(source, options = kNullPrototype) {
  options = converters.TextConsumeOptions(options, {
    __proto__: null,
    context: 'options',
  });
  try {
    new TextDecoder(options.encoding);
  } catch {
    throw new ERR_INVALID_ARG_VALUE.RangeError(
      'options.encoding', options.encoding);
  }
  const chunks = await collectAsync(source, options.signal, options.limit);
  const data = concatBytes(chunks);
  const decoder = new TextDecoder(options.encoding, {
    __proto__: null,
    fatal: true,
  });
  return decoder.decode(data);
}

/**
 * Collect bytes as ArrayBuffer from an async or sync source.
 * @param {AsyncIterable<Uint8Array[]>|Iterable<Uint8Array[]>} source
 * @param {{ signal?: AbortSignal, limit?: number }} [options]
 * @returns {Promise<ArrayBuffer>}
 */
async function arrayBuffer(source, options = kNullPrototype) {
  options = converters.ConsumeOptions(options, {
    __proto__: null,
    context: 'options',
  });
  const chunks = await collectAsync(source, options.signal, options.limit);
  return toArrayBuffer(concatBytes(chunks));
}

/**
 * Collect all chunks as an array from an async or sync source.
 * @param {AsyncIterable<Uint8Array[]>|Iterable<Uint8Array[]>} source
 * @param {{ signal?: AbortSignal, limit?: number }} [options]
 * @returns {Promise<Uint8Array[]>}
 */
async function array(source, options = kNullPrototype) {
  options = converters.ConsumeOptions(options, {
    __proto__: null,
    context: 'options',
  });
  return collectAsync(source, options.signal, options.limit);
}

/**
 * Read an async or sync source to completion, discarding every chunk.
 * @param {AsyncIterable<Uint8Array[]>|Iterable<Uint8Array[]>} source
 * @param {{ signal?: AbortSignal, limit?: number }} [options]
 * @returns {Promise<undefined>}
 */
async function dump(source, options = kNullPrototype) {
  options = converters.ConsumeOptions(options, {
    __proto__: null,
    context: 'options',
  });
  const signal = options.signal;
  const limit = options.limit;

  throwIfAborted(signal);

  const abortableSource = signal && isAsyncIterable(source) ?
    yieldAbortable(source, signal) : source;
  const normalized = from(abortableSource);
  const iterable = signal ? yieldAbortable(normalized, signal) : normalized;

  let totalBytes = 0;

  for await (const batch of iterable) {
    throwIfAborted(signal);
    // With no limit, just iterate through the stream completely.
    if (limit === undefined) continue;
    // Otherwise, calculate totalBytes and track the limit.
    for (let i = 0; i < batch.length; i++) {
      totalBytes += TypedArrayPrototypeGetByteLength(batch[i]);
      if (totalBytes > limit) {
        throw new ERR_OUT_OF_RANGE('totalBytes', `<= ${limit}`, totalBytes);
      }
    }
  }
}

// =============================================================================
// Tap Utilities
// =============================================================================

/**
 * Create a pass-through transform that observes chunks without modifying them.
 * @param {Function} callback
 * @returns {Function}
 */
function tap(callback) {
  validateFunction(callback, 'callback');
  return async (chunks, options) => {
    await callback(chunks, options);
    return chunks;
  };
}

/**
 * Create a sync pass-through transform that observes chunks.
 * @param {Function} callback
 * @returns {Function}
 */
function tapSync(callback) {
  validateFunction(callback, 'callback');
  return (chunks) => {
    callback(chunks);
    return chunks;
  };
}

// =============================================================================
// Drain Utility
// =============================================================================

/**
 * Wait for a drainable object's backpressure to clear.
 * @param {object} drainable
 * @returns {Promise<boolean>|null}
 */
function ondrain(drainable) {
  // getProtocolMethod() accepts objects and functions carrying the method.
  const protocol = getProtocolMethod(drainable, drainableProtocol);
  return protocol === undefined ?
    null : FunctionPrototypeCall(protocol, drainable);
}

// =============================================================================
// Merge Utility
// =============================================================================

const kNoMergeError = Symbol('kNoMergeError');

// An entry in merge()'s ready queue: a value from `iterator`, or, for a
// source that failed, `reason` with no iterator. Created for every merged
// chunk, so constructed rather than created as a dictionary-mode literal.
function MergeEntry(iterator, value, reason) {
  this.iterator = iterator;
  this.value = value;
  this.reason = reason;
}
MergeEntry.prototype = ObjectFreeze({ __proto__: null });

/**
 * Merge multiple async iterables by yielding values in temporal order.
 * @param {...(AsyncIterable<Uint8Array[]>|object)} args
 * @returns {AsyncIterable<Uint8Array[]>}
 */
/**
 * The iterator of merge(). Calls to next() are passed to the iterator of the
 * merged sources, created by `open()` on the first next(), which settles them
 * in order: the iterator of the source from from() for a single source, or
 * an async generator. return() is passed to it once no next() is pending,
 * and later calls wait for it.
 *
 * While a next() is pending, return() stops the merge at once, as pull()
 * does: the pending calls resolve with `{ done: true, value: undefined }`,
 * `interrupt()` lets the merge close the sources, and the iterator is closed
 * without waiting for it. The later results of the pending calls, and any
 * error from closing the iterator, are ignored.
 *
 * throw() waits until the pending next() calls have settled, and then stops
 * the merge as a return() made then would, ignoring errors from closing it,
 * and rejects with its argument. A return() made while it waits stops the
 * merge at once, and the throw() then rejects with its argument.
 */
class MergeIterator {
  #open;
  #interrupt;
  #signal;
  #iterator = null;
  // The settling functions of the pending next() calls, in order.
  #pending = new RingBuffer();
  // The promise of return() or throw() once one is called.
  #closing = null;
  // While a throw() waits for the pending next() calls, the function
  // resolving #closing.
  #resolveThrow = null;
  // Whether a next() call has rejected because `signal` aborted: every
  // pending and later next() call then rejects with its reason.
  #aborted = false;

  constructor(open, interrupt, signal) {
    this.#open = open;
    this.#interrupt = interrupt;
    this.#signal = signal;
  }

  next() {
    if (this.#closing !== null) {
      return PromisePrototypeThen(this.#closing, doneResult, doneResult);
    }
    if (this.#aborted) return PromiseReject(getAbortReason(this.#signal));
    let next;
    try {
      this.#iterator ??= this.#open();
      next = PromiseResolve(this.#iterator.next());
    } catch (error) {
      this.#closing = PromiseReject(error);
      markPromiseAsHandled(this.#closing);
      return this.#closing;
    }
    const promise = newPendingPromise();
    this.#pending.push(new PendingRequest(takeResolve(), takeReject()));
    PromisePrototypeThen(next, this.#onResult, this.#onError);
    return promise;
  }

  // Once stopped, #pending is empty, and the results are ignored.
  #onResult = (result) => {
    if (this.#pending.length === 0) return;
    this.#pending.shift().resolve(result);
    if (this.#pending.length === 0) this.#idle();
  };

  #onError = (error) => {
    if (this.#pending.length === 0) return;
    this.#pending.shift().reject(error);
    const signal = this.#signal;
    if (isAborted(signal) && error === getAbortReason(signal)) {
      // The merge stopped for the abort: the calls queued after this one
      // reject with the reason too, rather than report the end.
      this.#aborted = true;
      while (this.#pending.length > 0) this.#pending.shift().reject(error);
    }
    if (this.#pending.length === 0) this.#idle();
  };

  // The pending calls have settled: a throw() waiting for them closes the
  // iterator, as a return() made now would.
  #idle() {
    const resolve = this.#resolveThrow;
    if (resolve === null) return;
    this.#resolveThrow = null;
    resolve(this.#close(this.#iterator.return));
  }

  return(value) {
    if (this.#pending.length > 0) {
      // Pending, possibly with a throw() waiting.
      this.#stop();
      return PromiseResolve(new IterResult(true, value));
    }
    if (this.#closing !== null) {
      const settle = () => new IterResult(true, value);
      return PromisePrototypeThen(this.#closing, settle, settle);
    }
    if (this.#iterator === null) {
      this.#stop();
      return PromiseResolve(new IterResult(true, value));
    }
    return this.#close(this.#iterator.return, value);
  }

  throw(error) {
    const settle = () => { throw error; };
    if (this.#closing !== null) {
      return PromisePrototypeThen(this.#closing, settle, settle);
    }
    if (this.#iterator === null) {
      this.#stop();
      return PromiseReject(error);
    }
    if (this.#pending.length === 0) {
      return PromisePrototypeThen(
        this.#close(this.#iterator.return), settle, settle);
    }
    // Wait for the pending calls (see #idle()). Later calls wait for the
    // throw().
    const closing = newPendingPromise();
    this.#resolveThrow = takeResolve();
    takeReject();
    this.#closing = closing;
    return PromisePrototypeThen(closing, settle, settle);
  }

  // Pass return() or throw() on: later calls wait for it.
  #close(method, value) {
    let closing;
    try {
      closing = PromiseResolve(
        FunctionPrototypeCall(method, this.#iterator, value));
    } catch (error) {
      closing = PromiseReject(error);
    }
    this.#closing = closing;
    markPromiseAsHandled(closing);
    return closing;
  }

  // Stop before the iterator is opened, or while a next() is pending. A
  // throw() waiting for the pending calls then rejects without closing the
  // iterator again.
  #stop() {
    const resolveThrow = this.#resolveThrow;
    this.#resolveThrow = null;
    resolveThrow?.();
    this.#closing = kResolvedPromise;
    const iterator = this.#iterator;
    if (iterator === null) return;
    while (this.#pending.length > 0) {
      this.#pending.shift().resolve(new IterResult(true, undefined));
    }
    this.#interrupt?.();
    let closed;
    try {
      closed = iterator.return?.();
    } catch {
      // Ignored, see above.
      return;
    }
    markPromiseAsHandled(PromiseResolve(closed));
  }

  [SymbolAsyncIterator]() {
    return this;
  }
}
ObjectSetPrototypeOf(MergeIterator.prototype, null);

function doneResult() {
  return new IterResult(true, undefined);
}

function merge(...args) {
  let sources;
  let options;

  if (args.length > 0 && isMergeOptions(args[args.length - 1])) {
    options = args[args.length - 1];
    sources = ArrayPrototypeSlice(args, 0, -1);
  } else {
    sources = args;
  }

  options = converters.MergeOptions(options, {
    __proto__: null,
    context: 'options',
  });
  const { signal } = options;

  // Already aborted: no source is normalized, nor read.
  if (isAborted(signal)) return createAbortedIterable(getAbortReason(signal));

  // Normalize each source via from()
  const normalized = ArrayPrototypeMap(sources, (source) => from(source));

  if (normalized.length === 1 && signal === undefined) {
    // A single source without a signal is read without an async generator
    // layer for every batch.
    return {
      __proto__: null,
      [SymbolAsyncIterator]() {
        return new MergeIterator(
          () => normalized[0][SymbolAsyncIterator]());
      },
    };
  }

  // The async generator reading several sources, given the MergeIterator's
  // `control`.
  const merged = {
    __proto__: null,
    async *read(control) {
      throwIfAborted(signal);

      if (normalized.length === 0) return;

      // Multiple sources - use a ready queue so that batches that settle
      // between consumer pulls are drained synchronously without an extra
      // async tick per batch. Each source has at most one pending .next()
      // at a time. Every batch from every source is preserved.
      const ready = new RingBuffer();
      const pendingPulls = new SafeSet();
      let activeCount = normalized.length;
      let waitResolve = null;
      let onAbort;
      let stopped = false;

      // Stop the merge while the consumer's next() is pending (see
      // MergeIterator): the sources are closed, and the pending next() ends.
      control.interrupt = () => {
        control.interrupted = true;
        if (waitResolve) {
          waitResolve();
          waitResolve = null;
        }
      };

      if (signal) {
        onAbort = () => {
          if (waitResolve) {
            waitResolve();
            waitResolve = null;
          }
        };
        addAbortAlgorithm(signal, onAbort);
      }

      // Called when a source's .next() settles. Pushes the result into
      // the ready queue and wakes the consumer if it's waiting.
      const onSettled = (iterator, result) => {
        pendingPulls.delete(iterator);
        if (stopped) return;
        if (result.done) {
          activeCount--;
        } else {
          ready.push(new MergeEntry(iterator, result.value, undefined));
        }
        if (waitResolve) {
          waitResolve();
          waitResolve = null;
        }
      };

      const onRejected = (iterator, reason) => {
        pendingPulls.delete(iterator);
        if (stopped) return;
        ready.push(new MergeEntry(undefined, undefined, reason));
        if (waitResolve) {
          waitResolve();
          waitResolve = null;
        }
      };

      // Start one .next() per source
      const iterators = [];
      for (let i = 0; i < normalized.length; i++) {
        const iterator = normalized[i][SymbolAsyncIterator]();
        ArrayPrototypePush(iterators, iterator);
        pendingPulls.add(iterator);
        PromisePrototypeThen(
          iterator.next(),
          (r) => onSettled(iterator, r),
          (reason) => onRejected(iterator, reason),
        );
      }

      let primaryError = kNoMergeError;
      try {
        while (activeCount > 0 || ready.length > 0) {
          if (control.interrupted) return;
          throwIfAborted(signal);

          // Drain ready queue synchronously
          while (ready.length > 0) {
            const item = ready.shift();
            if (item.iterator === undefined) {
              throw item.reason;
            }
            yield item.value;
            pendingPulls.add(item.iterator);
            PromisePrototypeThen(
              item.iterator.next(),
              (r) => onSettled(item.iterator, r),
              (reason) => onRejected(item.iterator, reason),
            );
          }

          // If sources are still active, wait for the next settlement
          if (activeCount > 0) {
            await new Promise((resolve) => {
              waitResolve = resolve;
              if (isAborted(signal)) {
                waitResolve = null;
                resolve();
              }
            });
          }
        }
      } catch (err) {
        primaryError = err;
      } finally {
        stopped = true;
        if (onAbort !== undefined) {
          removeAbortAlgorithm(signal, onAbort);
        }
        // Clean up: return all iterators. Cleanup errors are not
        // swallowed - a broken iterator.return() (e.g., failing to
        // release a resource) should be visible to the caller.
        await cleanupIterators(
          iterators,
          primaryError,
          pendingPulls,
        );
      }
    },
  };

  return {
    __proto__: null,
    [SymbolAsyncIterator]() {
      const control = { __proto__: null, interrupted: false, interrupt: null };
      return new MergeIterator(() => merged.read(control),
                               () => control.interrupt?.(), signal);
    },
  };
}

async function cleanupIterators(iterators, primaryError, pendingPulls) {
  let cleanupError = kNoMergeError;
  await SafePromiseAllReturnVoid(iterators, async (iterator) => {
    if (iterator.return) {
      try {
        const result = iterator.return();
        if (pendingPulls.has(iterator)) {
          markPromiseAsHandled(result);
        } else {
          await result;
        }
      } catch (err) {
        // Keep the first cleanup error encountered.
        if (cleanupError === kNoMergeError) cleanupError = err;
      }
    }
  });
  if (cleanupError !== kNoMergeError) {
    if (primaryError !== kNoMergeError) {
      // Both a primary error and a cleanup error occurred.
      // Wrap in SuppressedError so neither is lost:
      // .error = primaryError, .suppressed = cleanupError.
      throw new SuppressedError(primaryError, cleanupError);
    }
    // No primary error - the cleanup error is the only error.
    throw cleanupError;
  }
  if (primaryError !== kNoMergeError) {
    throw primaryError;
  }
}

module.exports = {
  array,
  arrayBuffer,
  arrayBufferSync,
  arraySync,
  bytes,
  bytesSync,
  dump,
  dumpSync,
  merge,
  ondrain,
  tap,
  tapSync,
  text,
  textSync,
};
