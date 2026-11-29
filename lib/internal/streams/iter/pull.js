'use strict';

// New Streams API - Pull Pipeline
//
// pull(), pullSync(), pipeTo(), pipeToSync()
// Pull-through pipelines with transforms. Data flows on-demand from source
// through transforms to consumer.

const {
  ArrayBufferIsView,
  ArrayPrototypePush,
  ArrayPrototypeSlice,
  FunctionPrototypeCall,
  ObjectDefineProperty,
  ObjectFreeze,
  ObjectSetPrototypeOf,
  PromisePrototypeThen,
  PromiseReject,
  PromiseResolve,
  Symbol,
  SymbolAsyncIterator,
  SymbolIterator,
  TypedArrayPrototypeGetByteLength,
} = primordials;

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
    ERR_INVALID_RETURN_VALUE,
    ERR_INVALID_STATE,
    ERR_OUT_OF_RANGE,
  },
} = require('internal/errors');
const {
  addAbortAlgorithm,
  getAbortReason,
  isAborted,
  lazyDOMException,
  removeAbortAlgorithm,
  throwIfAborted,
} = require('internal/util');
const {
  isAnyArrayBuffer,
  isPromise,
} = require('internal/util/types');
const { isAbortSignal } = require('internal/abort_controller');

const {
  appendAsyncValueChunks,
  appendSyncValueChunks,
  arrayBufferViewToUint8Array,
  from,
  fromSync,
  isUint8ArrayBatch,
  kNextSyncBatch,
  kNextUncancellable,
} = require('internal/streams/iter/from');

const {
  IterResult,
  PipelineAbort,
  kActive,
  kDone,
  kResolvedPromise,
  newPendingPromise,
  takeReject,
  takeResolve,
  kStart,
  callWithByteView,
  checkFixedBatchChunk,
  createAbortedIterable,
  createBatchEntry,
  createOperationQueue,
  fixedBatchToEntry,
  isFixedUint8Array,
  isTransformObject,
  parsePullArgs,
  raceSignal,
  receiveBytes,
  snapshotFixedBatch,
  throwByteViewChanged,
  snapshotTransform,
  toUint8Array,
  validateBatchEntry,
  validateByteView,
} = require('internal/streams/iter/utils');
const {
  converters,
} = require('internal/streams/iter/webidl');

const {
  kValidatedTransform,
} = require('internal/streams/iter/types');

const { markPromiseAsHandled } = internalBinding('util');

// =============================================================================
// Type Guards and Helpers
// =============================================================================

/**
 * Check if a value is a Writer (has write method).
 * @returns {boolean}
 */
function hasMethod(value, name) {
  return typeof value?.[name] === 'function';
}

/**
 * Parse pipeTo/pipeToSync arguments: [...transforms, writer, options?]
 * @param {Array} args
 * @param {string} requiredMethod - 'write' for pipeTo, 'writeSync' for pipeToSync
 * @returns {{ transforms: Array, writer: object, options: unknown }}
 */
function parsePipeToArgs(args, requiredMethod) {
  if (args.length === 0) {
    throw new ERR_INVALID_ARG_VALUE('args', args, 'pipeTo requires a writer argument');
  }

  let options;
  let writerIndex = args.length - 1;

  // Check if last arg is options
  const last = args[args.length - 1];
  if (snapshotTransform(last) === undefined &&
      !hasMethod(last, requiredMethod)) {
    options = last;
    writerIndex = args.length - 2;
  }

  if (writerIndex < 0) {
    throw new ERR_INVALID_ARG_VALUE('args', args, 'pipeTo requires a writer argument');
  }

  const writer = args[writerIndex];
  if (!hasMethod(writer, requiredMethod)) {
    throw new ERR_INVALID_ARG_TYPE(
      'writer', `object with a ${requiredMethod} method`, writer);
  }

  const transforms = ArrayPrototypeSlice(args, 0, writerIndex);
  for (let i = 0; i < transforms.length; i++) {
    const transform = snapshotTransform(transforms[i]);
    if (transform === undefined) {
      throw new ERR_INVALID_ARG_TYPE(
        `transforms[${i}]`, ['Function', 'Object with transform()'],
        transforms[i]);
    }
    transforms[i] = transform;
  }

  return {
    __proto__: null,
    transforms,
    writer,
    options,
  };
}

// =============================================================================
// Transform Output Normalization
// =============================================================================

// The output of a transform (a stateless transform's result, or a value a
// stateful transform yields) is normalized as from() and fromSync() normalize
// a value (see normalizeAsyncValue() and normalizeSyncValue() in from.js),
// into a single batch, or null if there are no chunks. The common cases are
// handled synchronously by normalizeTransformResultFast(), and the rest
// (protocols, iterables, and in async mode nested promises and async
// iterables) by appendSyncValueChunks() and appendAsyncValueChunks().

/**
 * Normalize a transform result in the common cases, synchronously.
 * @param {any} result
 * @returns {Uint8Array[]|null|undefined} The batch, null if there is no
 *   output, or undefined if `result` has to be normalized by
 *   normalizeTransformOutputSync() or normalizeTransformOutputAsync().
 */
function normalizeTransformResultFast(result) {
  if (result === null) return null;
  if (isUint8ArrayBatch(result)) {
    return result.length === 0 ? null : result;
  }
  if (isFixedUint8Array(result)) return [result];
  if (typeof result === 'string') return [toUint8Array(result)];
  if (isAnyArrayBuffer(result)) return [receiveBytes(result)];
  if (ArrayBufferIsView(result)) return [arrayBufferViewToUint8Array(result)];
}

/**
 * Normalize a transform result in a sync pipeline, as fromSync() normalizes
 * a value: promises, async iterables and toAsyncStreamable objects are
 * rejected.
 * @param {any} result
 * @returns {Uint8Array[]|null} The batch, or null if there is no output.
 */
function normalizeTransformOutputSync(result) {
  const fast = normalizeTransformResultFast(result);
  if (fast !== undefined) return fast;
  const batch = [];
  appendSyncValueChunks(batch, result);
  return batch.length === 0 ? null : batch;
}

/**
 * Normalize a transform result in an async pipeline, as from() normalizes a
 * value: nested promises are waited for, and nested async iterables read.
 * The caller waits for a promise returned by the transform first.
 * @param {any} result - Not a promise
 * @returns {Uint8Array[]|null|Promise<Uint8Array[]|null>} The batch, or null
 *   if there is no output, or a promise of one if it has to be waited for.
 *   May throw synchronously.
 */
function normalizeTransformOutputAsync(result) {
  const fast = normalizeTransformResultFast(result);
  if (fast !== undefined) return fast;
  const batch = [];
  const pending = appendAsyncValueChunks(batch, result);
  if (pending === undefined) return batch.length === 0 ? null : batch;
  return PromisePrototypeThen(
    pending, () => (batch.length === 0 ? null : batch));
}

/**
 * normalizeTransformOutputAsync() of a value that may be a promise, always
 * giving a promise.
 * @param {any} result
 * @returns {Promise<Uint8Array[]|null>}
 */
async function normalizeTransformValueAsync(result) {
  if (isPromise(result)) result = await result;
  return normalizeTransformOutputAsync(result);
}

// =============================================================================
// Sync Pipeline Implementation
// =============================================================================

/**
 * Apply a fused run of stateless sync transforms.
 * @param {Iterable<Uint8Array[]>} source
 * @param {Array<Function>} run - Array of stateless transform functions
 * @yields {Uint8Array[]}
 */
function* applyFusedStatelessSyncTransforms(source, run, stopState) {
  for (const chunks of source) {
    let current = chunks;
    for (let i = 0; i < run.length; i++) {
      // Called with `this` undefined, so the run is not exposed.
      const fn = run[i];
      current = normalizeTransformOutputSync(fn(current));
      if (current === null) break;
    }
    if (current !== null) yield current;
  }
  // A stopped pipeline is not flushed (see pullSyncWithConsumerStop()).
  if (stopState !== undefined && stopState.stopped) return;
  // Flush each transform after all upstream data, including data emitted by
  // earlier flushes, has been processed by that transform.
  let pending = [];
  for (let i = 0; i < run.length; i++) {
    const next = [];
    const fn = run[i];
    for (let j = 0; j < pending.length; j++) {
      const batch = normalizeTransformOutputSync(fn(pending[j]));
      if (batch !== null) next[next.length] = batch;
    }
    const batch = normalizeTransformOutputSync(fn(null));
    if (batch !== null) next[next.length] = batch;
    pending = next;
  }
  for (let i = 0; i < pending.length; i++) {
    yield pending[i];
  }
}

/**
 * Apply a single stateful sync transform to a source.
 * @yields {Uint8Array[]}
 */
function* withFlushSync(source, stopState) {
  yield* source;
  if (stopState !== undefined && stopState.stopped) return;
  yield null;
}

function* applyStatefulSyncTransform(source, transform, receiver, stopState) {
  const output = FunctionPrototypeCall(
    transform, receiver, withFlushSync(source, stopState));
  for (const item of output) {
    const batch = normalizeTransformOutputSync(item);
    if (batch !== null) yield batch;
  }
}

/**
 * Create a sync pipeline from source through transforms.
 * @param {Iterable<Uint8Array[]>} source
 * @param {Array} transforms
 * @param {{ stopped: boolean }} [stopState] - Once `stopped` is set, the end
 *   of the source does not flush the transforms.
 * @yields {Uint8Array[]}
 */
function* createSyncPipeline(source, transforms, stopState) {
  let current = source;

  // Apply transforms - fuse consecutive stateless transforms into a single
  // generator layer to avoid unnecessary generator ticks.
  let statelessRun = [];

  for (let i = 0; i < transforms.length; i++) {
    const transform = transforms[i];
    if (isTransformObject(transform)) {
      if (statelessRun.length > 0) {
        current = applyFusedStatelessSyncTransforms(current, statelessRun,
                                                    stopState);
        statelessRun = [];
      }
      current = applyStatefulSyncTransform(
        current, transform.transform, transform.receiver, stopState);
    } else {
      ArrayPrototypePush(statelessRun, transform);
    }
  }
  if (statelessRun.length > 0) {
    current = applyFusedStatelessSyncTransforms(current, statelessRun,
                                                stopState);
  }

  yield* current;
}

// =============================================================================
// Async Pipeline Implementation
// =============================================================================

// The options object passed to an async transform: one for each transform of
// a pipeline, passed to every call of a stateless transform. Its `signal` is
// the pipeline's signal, created by `abort` when first read (see
// PipelineAbort): until then it is an accessor, which replaces itself with a
// data property holding the signal. The prototype is frozen and has no
// %Object.prototype% in its chain, and the non-enumerable `constructor` lets
// util.inspect() print the options as `TransformOptions { signal }`.
function TransformOptions(abort) {
  ObjectDefineProperty(this, 'signal', {
    __proto__: null,
    configurable: true,
    enumerable: true,
    get() {
      const signal = abort.signal;
      ObjectDefineProperty(this, 'signal', {
        __proto__: null,
        configurable: true,
        enumerable: true,
        value: signal,
        writable: true,
      });
      return signal;
    },
    set(value) {
      ObjectDefineProperty(this, 'signal', {
        __proto__: null,
        configurable: true,
        enumerable: true,
        value,
        writable: true,
      });
    },
  });
}
TransformOptions.prototype = ObjectFreeze(ObjectDefineProperty(
  { __proto__: null }, 'constructor',
  { __proto__: null, value: TransformOptions }));

// The options for each function of a fused run of stateless transforms.
function createRunOptions(run, abort) {
  const options = [];
  for (let i = 0; i < run.length; i++) {
    options[i] = new TransformOptions(abort);
  }
  return options;
}

/**
 * Close an async iterator as for await does: for a throw completion
 * (`quiet`), wait for it but ignore errors; otherwise reject on errors and
 * on a result that is not an object.
 * @param {object} iterator
 * @param {boolean} quiet
 * @returns {Promise<void>}
 */
function closeAsyncIterator(iterator, quiet) {
  let promise;
  try {
    const returnMethod = iterator.return;
    if (returnMethod === undefined || returnMethod === null) {
      return kResolvedPromise;
    }
    promise = PromiseResolve(FunctionPrototypeCall(returnMethod, iterator));
  } catch (error) {
    return quiet ? kResolvedPromise : PromiseReject(error);
  }
  if (quiet) return PromisePrototypeThen(promise, undefined, () => {});
  return PromisePrototypeThen(promise, (result) => {
    if ((typeof result !== 'object' && typeof result !== 'function') ||
        result === null) {
      throw new ERR_INVALID_RETURN_VALUE(
        'an object', 'iterator.return()', result);
    }
  });
}

/**
 * Apply a fused run of stateless transforms to a batch from transform
 * `index` on, given the result of that transform, when the result has to be
 * waited for or normalized asynchronously.
 * @param {Array<Function>} run
 * @param {number} index
 * @param {any} result - The result of `run[index]`
 * @param {TransformOptions[]} runOptions - The options of each function
 * @yields {Uint8Array[]}
 */
async function* continueFusedStatelessBatch(run, index, result, runOptions) {
  let current;
  for (let i = index; ;) {
    if (isPromise(result)) result = await result;
    current = normalizeTransformOutputAsync(result);
    if (isPromise(current)) current = await current;
    if (current === null) return;
    if (++i === run.length) break;
    const fn = run[i];
    result = fn(current, runOptions[i]);
  }
  yield current;
}

/**
 * Flush a fused run of stateless transforms once the source has ended:
 * flush each transform after all upstream data, including data emitted by
 * earlier flushes, has been processed by that transform.
 * @param {Array<Function>} run
 * @param {TransformOptions[]} runOptions - The options of each function
 * @yields {Uint8Array[]}
 */
async function* flushFusedStatelessAsyncTransforms(run, runOptions) {
  let pending = [];
  for (let i = 0; i < run.length; i++) {
    const next = [];
    const fn = run[i];
    for (let j = 0; j <= pending.length; j++) {
      // The flush signal (null) follows the pending batches.
      let result = fn(j < pending.length ? pending[j] : null, runOptions[i]);
      if (isPromise(result)) result = await result;
      let batch = normalizeTransformOutputAsync(result);
      if (isPromise(batch)) batch = await batch;
      if (batch !== null) next[next.length] = batch;
    }
    pending = next;
  }
  for (let i = 0; i < pending.length; i++) {
    yield pending[i];
  }
}

// Returned by applyBatch() below when a batch is processed by a delegate.
const kDelegated = Symbol('kDelegated');

/**
 * Apply a fused run of stateless async transforms to a source.
 * All transforms in the run are applied in a tight synchronous loop per batch,
 * avoiding the overhead of N async generator ticks for N transforms.
 *
 * This is what an async generator looping over the source with for await
 * would do, written out by hand, as an async generator layer costs several
 * promises and an async frame for every batch: when the transforms return
 * batches or chunks synchronously, a batch takes a single promise. Results
 * that have to be waited for or normalized asynchronously, and the flush
 * once the source has ended, are handled by async generators. As with an
 * async generator looping over the source:
 * - the source is opened by the first next(), and calls made while one is in
 *   progress are queued;
 * - an error from the source ends the iteration without closing it, and an
 *   error from a transform closes it, ignoring errors from closing it;
 * - return() and throw() are passed to the async generator handling a batch,
 *   if any, and close the source unless it has ended; return() propagates
 *   errors from closing it, throw() ignores them.
 *
 * Each function of the run is passed its own options object on every call.
 * @param {AsyncIterable<Uint8Array[]>} source
 * @param {Array<Function>} run - Array of stateless transform functions
 * @param {PipelineAbort} abort - The pipeline's abort state
 * @returns {AsyncIterator<Uint8Array[]>}
 */
function applyFusedStatelessAsyncTransforms(source, run, abort) {
  const runOptions = createRunOptions(run, abort);
  let state = kStart;
  let iterator;
  let nextMethod;
  // Whether the source has ended, and the run is being flushed.
  let sourceDone = false;
  // An async generator yielding the output of a batch, or of the flush.
  let delegate = null;
  const operations = createOperationQueue();

  function finish(result) {
    operations.settled();
    return result;
  }

  function fail(error) {
    state = kDone;
    operations.settled();
    throw error;
  }

  // Like for await when its body throws: close the source, keep the error.
  function onBodyError(error) {
    delegate = null;
    state = kDone;
    return PromisePrototypeThen(
      closeAsyncIterator(iterator, true), () => fail(error));
  }

  function onDelegateError(error) {
    if (!sourceDone) return onBodyError(error);
    delegate = null;
    return fail(error);
  }

  function onDelegateResult(result) {
    if (!result.done) return finish(new IterResult(false, result.value));
    delegate = null;
    if (!sourceDone) return pullSource();
    state = kDone;
    return finish(new IterResult(true, undefined));
  }

  function pullDelegate() {
    return PromisePrototypeThen(
      delegate.next(), onDelegateResult, onDelegateError);
  }

  // Apply the run to a batch synchronously: returns the output batch, null
  // if there is none, or kDelegated if `delegate` is to produce it.
  function applyBatch(chunks) {
    let current = chunks;
    for (let i = 0; i < run.length; i++) {
      const fn = run[i];
      const result = fn(current, runOptions[i]);
      if (isPromise(result)) {
        delegate = continueFusedStatelessBatch(run, i, result, runOptions);
        return kDelegated;
      }
      current = normalizeTransformResultFast(result);
      if (current === undefined) {
        current = normalizeTransformOutputAsync(result);
        if (isPromise(current)) {
          // The batch, once normalized, is the result of the transform as
          // continueFusedStatelessBatch() sees it.
          delegate = continueFusedStatelessBatch(run, i, current, runOptions);
          return kDelegated;
        }
      }
      if (current === null) return null;
    }
    return current;
  }

  function onSourceResult(result) {
    let value;
    try {
      if ((typeof result !== 'object' && typeof result !== 'function') ||
          result === null) {
        throw new ERR_INVALID_RETURN_VALUE(
          'an object', 'iterator.next()', result);
      }
      if (result.done) {
        sourceDone = true;
        // A pipeline that has been aborted (its consumer stopped, its signal
        // aborted or it failed) does not flush its transforms: the source
        // can still end after the abort, as a pending read is released.
        if (abort.aborted) {
          state = kDone;
          return finish(new IterResult(true, undefined));
        }
        delegate = flushFusedStatelessAsyncTransforms(run, runOptions);
        return pullDelegate();
      }
      value = result.value;
    } catch (error) {
      return fail(error);
    }
    let batch;
    try {
      batch = applyBatch(value);
    } catch (error) {
      return onBodyError(error);
    }
    if (batch === kDelegated) return pullDelegate();
    if (batch === null) return pullSource();
    return finish(new IterResult(false, batch));
  }

  function pullSource() {
    let promise;
    try {
      promise = PromiseResolve(FunctionPrototypeCall(nextMethod, iterator));
    } catch (error) {
      return fail(error);
    }
    return PromisePrototypeThen(promise, onSourceResult, fail);
  }

  function doNext() {
    if (state === kDone) {
      return PromiseResolve(finish(new IterResult(true, undefined)));
    }
    if (state === kStart) {
      try {
        iterator = source[SymbolAsyncIterator]();
        nextMethod = iterator.next;
      } catch (error) {
        state = kDone;
        operations.settled();
        return PromiseReject(error);
      }
      state = kActive;
    }
    try {
      return PromiseResolve(delegate !== null ? pullDelegate() : pullSource());
    } catch (error) {
      return PromiseReject(error);
    }
  }

  function doReturn(value) {
    const result = new IterResult(true, value);
    if (state !== kActive) {
      state = kDone;
      return PromiseResolve(finish(result));
    }
    state = kDone;
    const pending = delegate;
    delegate = null;
    const open = sourceDone ? null : iterator;
    let closed;
    if (pending === null) {
      closed = open === null ? kResolvedPromise :
        closeAsyncIterator(open, false);
    } else {
      // Close the delegate, then the source. If closing the delegate fails,
      // the source is still closed and the error kept.
      closed = PromisePrototypeThen(
        closeAsyncIterator(pending, false),
        () => (open === null ? undefined : closeAsyncIterator(open, false)),
        (error) => {
          if (open === null) throw error;
          return PromisePrototypeThen(closeAsyncIterator(open, true), () => {
            throw error;
          });
        });
    }
    return PromisePrototypeThen(closed, () => finish(result), fail);
  }

  function doThrow(error) {
    if (state !== kActive) {
      state = kDone;
      operations.settled();
      return PromiseReject(error);
    }
    state = kDone;
    const pending = delegate;
    delegate = null;
    // The delegate rethrows `error` (as yield* would see it do).
    let closed = pending === null ? kResolvedPromise :
      PromisePrototypeThen(pending.throw(error), undefined, () => {});
    if (!sourceDone) {
      closed = PromisePrototypeThen(
        closed, () => closeAsyncIterator(iterator, true));
    }
    return PromisePrototypeThen(closed, () => fail(error));
  }

  return ObjectSetPrototypeOf({
    next() { return operations.run(doNext); },
    return(value) { return operations.run(doReturn, value); },
    throw(error) { return operations.run(doThrow, error); },
    [SymbolAsyncIterator]() { return this; },
  }, null);
}

/**
 * The source of a stateful transform: what an async generator doing
 * `yield* source; yield null;` would yield, written out by hand, as it is
 * read for every batch. Reads are passed to
 * the source's iterator, with one reaction each; once it is done, null is
 * yielded once, as the flush signal. return() and throw() are passed on as
 * yield* does. Once `abort` has aborted, the end of the source is passed on
 * without the flush signal (see applyFusedStatelessAsyncTransforms()).
 * @param {AsyncIterable<Uint8Array[]>} source
 * @param {PipelineAbort} abort - The pipeline's abort state
 * @returns {AsyncIterator<Uint8Array[]|null>}
 */
function createFlushSource(source, abort) {
  let iterator = null;
  // Whether the source is done, and the flush signal yielded; then the
  // source is ended.
  let sourceDone = false;
  let done = false;

  function onResult(result) {
    if ((typeof result !== 'object' && typeof result !== 'function') ||
        result === null) {
      done = true;
      throw new ERR_INVALID_RETURN_VALUE(
        'an object', 'iterator.next()', result);
    }
    if (result.done) {
      sourceDone = true;
      if (abort.aborted) {
        done = true;
        return new IterResult(true, undefined);
      }
      return new IterResult(false, null);
    }
    return new IterResult(false, result.value);
  }

  function onError(error) {
    done = true;
    throw error;
  }

  return ObjectSetPrototypeOf({
    next() {
      if (done || sourceDone) {
        done = true;
        return PromiseResolve(new IterResult(true, undefined));
      }
      try {
        iterator ??= source[SymbolAsyncIterator]();
        return PromisePrototypeThen(PromiseResolve(iterator.next()),
                                    onResult, onError);
      } catch (error) {
        done = true;
        return PromiseReject(error);
      }
    },
    return(value) {
      const result = new IterResult(true, value);
      if (done || sourceDone || iterator === null) {
        done = true;
        return PromiseResolve(result);
      }
      done = true;
      return PromisePrototypeThen(closeAsyncIterator(iterator, false),
                                  () => result);
    },
    throw(error) {
      if (done || sourceDone || iterator === null) {
        done = true;
        return PromiseReject(error);
      }
      try {
        const throwMethod = iterator.throw;
        if (throwMethod === undefined || throwMethod === null) {
          // As yield*: close the source, then throw a TypeError.
          done = true;
          return PromisePrototypeThen(closeAsyncIterator(iterator, false),
                                      () => {
                                        throw new ERR_INVALID_STATE.TypeError(
                                          'The iterator does not provide ' +
                                          'a \'throw\' method');
                                      });
        }
        return PromisePrototypeThen(
          PromiseResolve(FunctionPrototypeCall(throwMethod, iterator, error)),
          onResult, onError);
      } catch (thrown) {
        done = true;
        return PromiseReject(thrown);
      }
    },
    [SymbolAsyncIterator]() { return this; },
  }, null);
}

/**
 * The source of a validated stateful transform (e.g. compression), which
 * handles the end of its source itself, without the flush signal: reads are
 * passed to the source's iterator, but once `abort` has aborted (for example
 * by a return() while a read is pending), the end of the source is reported
 * as the abort, so that the transform stops without finishing its output.
 * @param {AsyncIterable<Uint8Array[]>} source
 * @param {PipelineAbort} abort - The pipeline's abort state
 * @returns {AsyncIterator<Uint8Array[]>}
 */
function createValidatedSource(source, abort) {
  let iterator = null;

  function onResult(result) {
    if (abort.aborted && result?.done === true) throw abort.reason;
    return result;
  }

  return ObjectSetPrototypeOf({
    next() {
      iterator ??= source[SymbolAsyncIterator]();
      return PromisePrototypeThen(PromiseResolve(iterator.next()), onResult);
    },
    return(value) {
      const it = iterator;
      if (it === null || it.return == null) {
        return PromiseResolve(new IterResult(true, value));
      }
      return FunctionPrototypeCall(it.return, it, value);
    },
    [SymbolAsyncIterator]() { return this; },
  }, null);
}

// Iterate the output of a stateful transform as for await does, for outputs
// that are not async iterables: see createStatefulTransformIterator().
async function* yieldStatefulOutput(output) {
  for await (const item of output) {
    let batch = normalizeTransformOutputAsync(item);
    if (isPromise(batch)) batch = await batch;
    if (batch !== null) yield batch;
  }
}

/**
 * A stateful transform applied to `source`: what an async generator doing
 * `for await (const item of output)` over the transform's output would
 * yield, written out by hand, as it runs for every batch. The transform is
 * called on the first next(), with createFlushSource(source), or with
 * createValidatedSource(source) for a validated transform (e.g.
 * compression), whose output needs no normalization. An output that is not an async iterable
 * is read by the async generator instead (yieldStatefulOutput()).
 * @param {AsyncIterable<Uint8Array[]>} source
 * @param {Function} transform
 * @param {object} receiver
 * @param {TransformOptions} options
 * @param {PipelineAbort} abort
 * @param {boolean} validated
 * @returns {AsyncIterator<Uint8Array[]>}
 */
function createStatefulTransformIterator(
  source, transform, receiver, options, abort, validated) {
  let state = kStart;
  let iterator;
  let nextMethod;

  function pull() {
    return PromisePrototypeThen(
      PromiseResolve(FunctionPrototypeCall(nextMethod, iterator)),
      onItem, onError);
  }

  function onItem(result) {
    if ((typeof result !== 'object' && typeof result !== 'function') ||
        result === null) {
      state = kDone;
      throw new ERR_INVALID_RETURN_VALUE(
        'an object', 'iterator.next()', result);
    }
    if (result.done) {
      state = kDone;
      // Without the flush signal there is no extra read to give the
      // pipeline a chance to see an abort.
      if (validated) abort.throwIfAborted();
      return new IterResult(true, undefined);
    }
    const item = result.value;
    if (validated) {
      return item.length > 0 ? new IterResult(false, item) : pull();
    }
    if (item === null) return pull();
    if (isUint8ArrayBatch(item)) {
      return item.length > 0 ? new IterResult(false, item) : pull();
    }
    if (isFixedUint8Array(item)) return new IterResult(false, [item]);
    // Slow path: normalize the item as from() does. An error doing so
    // closes the output, as for await does when its body throws.
    const normalized = normalizeTransformValueAsync(item);
    return PromisePrototypeThen(normalized, (batch) => {
      return batch !== null ? new IterResult(false, batch) : pull();
    }, (error) => {
      state = kDone;
      return PromisePrototypeThen(closeAsyncIterator(iterator, true), () => {
        throw error;
      });
    });
  }

  function onError(error) {
    state = kDone;
    throw error;
  }

  return ObjectSetPrototypeOf({
    next() {
      if (state === kDone) {
        return PromiseResolve(new IterResult(true, undefined));
      }
      if (state === kStart) {
        state = kActive;
        try {
          const output = FunctionPrototypeCall(
            transform, receiver,
            validated ? createValidatedSource(source, abort) :
              createFlushSource(source, abort), options);
          if (output != null &&
              typeof output[SymbolAsyncIterator] === 'function') {
            iterator = output[SymbolAsyncIterator]();
          } else {
            // Iterated as for await would: sync iterables, and errors.
            iterator = yieldStatefulOutput(output);
          }
          nextMethod = iterator.next;
        } catch (error) {
          state = kDone;
          return PromiseReject(error);
        }
      }
      try {
        return pull();
      } catch (error) {
        state = kDone;
        return PromiseReject(error);
      }
    },
    return(value) {
      const result = new IterResult(true, value);
      if (state !== kActive) {
        state = kDone;
        return PromiseResolve(result);
      }
      state = kDone;
      return PromisePrototypeThen(closeAsyncIterator(iterator, false),
                                  () => result);
    },
    throw(error) {
      if (state !== kActive) {
        state = kDone;
        return PromiseReject(error);
      }
      state = kDone;
      return PromisePrototypeThen(closeAsyncIterator(iterator, true),
                                  () => { throw error; });
    },
    [SymbolAsyncIterator]() { return this; },
  }, null);
}

/**
 * The source of a pipeline, as its transforms read it: passes reads to the
 * source's iterator as they are, so that reading costs nothing more, and
 * lets the pipeline close the source's iterator when it is aborted, without
 * waiting for a pending read to complete. The source's return() is called
 * at most once.
 */
class PipelineSource {
  #source;
  #abort;
  #iterator = null;
  #closed = false;
  // Whether a from() source is read with kNextUncancellable (see the
  // constructor).
  #uncancellable;

  // `uncancellable`: whether nothing but stream/iter code waits for the
  // reads, so that a read pending when the pipeline aborts can be left to
  // settle when the source's next() does. The pipeline rejects its own
  // pending pull and ignores the read, and closing the source still calls
  // its return() at once. This saves every read of a from() source a
  // promise of its own. A stateful transform reads the source in user code
  // (its generator waits for the read), so with one the reads stay
  // cancellable, and an abort rejects them at once.
  constructor(source, abort, uncancellable) {
    this.#source = source;
    this.#abort = abort;
    this.#uncancellable = uncancellable;
  }

  [SymbolAsyncIterator]() {
    return this;
  }

  next() {
    if (this.#abort.aborted) return PromiseReject(this.#abort.reason);
    if (this.#closed) return PromiseResolve(new IterResult(true, undefined));
    if (this.#iterator === null) {
      this.#iterator = this.#source[SymbolAsyncIterator]();
      if (this.#iterator[kNextUncancellable] === undefined) {
        this.#uncancellable = false;
      }
    }
    if (this.#uncancellable) return this.#iterator[kNextUncancellable](true);
    return this.#iterator.next();
  }

  return(value) {
    const iterator = this.#iterator;
    if (this.#closed || iterator === null) {
      this.#closed = true;
      return PromiseResolve(new IterResult(true, value));
    }
    this.#closed = true;
    const returnMethod = iterator.return;
    if (returnMethod === undefined || returnMethod === null) {
      return PromiseResolve(new IterResult(true, value));
    }
    return FunctionPrototypeCall(returnMethod, iterator, value);
  }

  throw(error) {
    // As for await closes the source when its body throws.
    return PromisePrototypeThen(this.return(), () => { throw error; });
  }

  // Close the source's iterator for an abort, without waiting, ignoring
  // errors from closing it.
  close() {
    const iterator = this.#iterator;
    if (this.#closed || iterator === null) {
      this.#closed = true;
      return;
    }
    this.#closed = true;
    try {
      const returnMethod = iterator.return;
      if (returnMethod !== undefined && returnMethod !== null) {
        markPromiseAsHandled(PromiseResolve(
          FunctionPrototypeCall(returnMethod, iterator)));
      }
    } catch {
      // The abort takes precedence over errors closing the source.
    }
  }
}

function hasTransformObject(transforms) {
  for (let i = 0; i < transforms.length; i++) {
    if (isTransformObject(transforms[i])) return true;
  }
  return false;
}

/**
 * Build the chain of transform layers of a pipeline.
 * @param {AsyncIterable<Uint8Array[]>} normalized
 * @param {Array} transforms
 * @param {PipelineAbort} abort - The pipeline's abort state
 * @param {Array} statefulLayers - The layers of the stateful transforms are
 *   added to it, innermost first
 * @returns {AsyncIterable<Uint8Array[]>}
 */
function createAsyncTransformLayers(normalized, transforms, abort,
                                    statefulLayers) {
  // Apply transforms - fuse consecutive stateless transforms into a single
  // layer to avoid unnecessary async ticks.
  //
  // Each transform gets its own options object, created here once and passed
  // to every call of the transform: transforms may mutate the options
  // object, and must not be able to change the options another transform
  // sees.
  let current = normalized;
  let statelessRun = [];

  for (let i = 0; i < transforms.length; i++) {
    const transform = transforms[i];
    if (isTransformObject(transform)) {
      // Flush any accumulated stateless run before the stateful transform
      if (statelessRun.length > 0) {
        current = applyFusedStatelessAsyncTransforms(current, statelessRun,
                                                     abort);
        statelessRun = [];
      }
      const opts = new TransformOptions(abort);
      current = createStatefulTransformIterator(
        current, transform.transform, transform.receiver, opts, abort,
        transform[kValidatedTransform] === true);
      ArrayPrototypePush(statefulLayers, current);
    } else {
      ArrayPrototypePush(statelessRun, transform);
    }
  }
  // Flush remaining stateless run
  if (statelessRun.length > 0) {
    current = applyFusedStatelessAsyncTransforms(current, statelessRun,
                                                 abort);
  }
  return current;
}

// Methods of a pull() pipeline's iterator for pullWithConsumerCleanup(): one
// tears the pipeline down as an abort of its signal does, for a cancel() of
// the consumer with a reason, and one sets a function that throw() calls
// once it runs, when no earlier call is pending.
const kAbortPipeline = Symbol('kAbortPipeline');
const kSetThrowHook = Symbol('kSetThrowHook');

// A method of a push readable's iterator: stop reading as return() does, but
// error the writer with the given reason (see DuplexChannel abort()).
const kCancelConsumer = Symbol('kCancelConsumer');

/**
 * The iterator of a pull() pipeline, also used by pipeTo() for transforms: an
 * async iterator doing what an async generator would, written out by hand to
 * avoid an async generator layer for every batch (see
 * applyFusedStatelessAsyncTransforms()).
 *
 * The pipeline's abort state (a PipelineAbort) gives the transforms their
 * signal. The pipeline is aborted when `signal` aborts, when the consumer
 * stops early with return() or throw(), and with the error when it fails.
 * An abort is handled here, once, instead of in every layer:
 * - a pull that is pending rejects at once with the abort reason, after the
 *   source's return() is called, without waiting for it (any later result of
 *   the transforms is ignored);
 * - the source is read through a PipelineSource, which rejects reads once
 *   the pipeline is aborted;
 * - each batch, and the end, is passed on only if the pipeline has not been
 *   aborted.
 * When `signal` aborts, the pull that observes it and every later pull reject
 * with its reason, and the transforms are closed. When the consumer stops,
 * later pulls report the end. When it calls return() while a pull is
 * pending, that pull and those queued after it report the end at once, as
 * does return(), and the source and the transforms are closed without
 * waiting (see interrupt()). throw() is queued as next() is: once the calls
 * before it have settled, it stops the pipeline as return() would then,
 * and rejects with its argument.
 *
 * A pending pull can only be rejected at once if it is a promise of its own,
 * one more for every batch. Without a signal, pipeTo() never stops the
 * pipeline while a pull is pending, so it passes `interruptible` as false
 * and each pull is the promise of the reaction to the transforms' result.
 * @param {AsyncIterable<Uint8Array[]>} source
 * @param {Array} transforms
 * @param {AbortSignal} [signal]
 * @param {boolean} [interruptible]
 * @returns {AsyncIterator<Uint8Array[]>}
 */
function createAsyncPipeline(source, transforms, signal,
                             interruptible = true) {
  let state = kStart;
  // Whether `signal` has aborted the pipeline: pulls then reject.
  let signalAborted = isAborted(signal);
  let abort;
  let pipelineSource;
  let iterator;
  let nextMethod;
  // The layers of the stateful transforms, innermost first (see
  // closeTransforms()).
  const statefulLayers = [];
  // The settling functions of the pending pull, if any. The operation queue
  // runs one pull at a time.
  let resolvePull = null;
  let rejectPull = null;
  // Whether the consumer has called return(), or a throw() has run: later
  // pulls report the end, even once `signal` has aborted.
  let consumerStopped = false;
  // See kSetThrowHook.
  let throwHook = null;
  const operations = createOperationQueue();

  const self = ObjectSetPrototypeOf({
    next() { return operations.run(doNext); },
    return(value) {
      consumerStopped = true;
      if (resolvePull !== null) return interrupt(value);
      stop();
      return operations.run(doReturn, value);
    },
    throw(error) { return operations.run(doThrow, error); },
    [kAbortPipeline](reason) {
      if (state !== kActive) {
        state = kDone;
        return;
      }
      abortPipeline(reason, true);
    },
    [kSetThrowHook](hook) {
      throwHook = hook;
    },
    [SymbolAsyncIterator]() { return this; },
  }, null);

  // The handle of the weakly held abort algorithm onSignalAbort.
  let signalAbortHandle;

  function onSignalAbort() {
    if (state === kDone) return;
    signalAborted = true;
    // Close the transforms too; their errors are ignored, the pull rejects
    // with the abort reason.
    abortPipeline(getAbortReason(signal), true);
  }

  function removeSignalListener() {
    if (signal !== undefined && state !== kStart) {
      removeAbortAlgorithm(signal, signalAbortHandle);
    }
  }

  // Abort the pipeline: the transforms' signal at once, then close the
  // source and reject the pending pull, if any. The signal can abort while
  // the source or a transform is called, so these wait for a microtask, for
  // that call to return. A result of the transforms that comes later is
  // ignored.
  function abortPipeline(reason, withTransforms) {
    state = kDone;
    removeSignalListener();
    abort.abort(reason);
    const reject = rejectPull;
    resolvePull = rejectPull = null;
    PromisePrototypeThen(kResolvedPromise, () => {
      // Outermost first: the transforms, then the source.
      if (withTransforms) closeTransforms(true);
      pipelineSource.close();
      if (reject !== null) {
        operations.settled();
        reject(reason);
      }
    });
  }

  // The consumer stops early, with no pull pending (see interrupt()): abort
  // the pipeline at once, so that the transforms see their signal aborted
  // before doReturn() or doThrow() closes them.
  function stop() {
    if (state !== kActive) return;
    abort.abort(lazyDOMException('Aborted', 'AbortError'));
  }

  // return() while a pull is pending: abort the pipeline, so that the
  // transforms see their signal aborted, settle the pending pull and those
  // queued after it with the end at once, and close the source and the
  // transforms without waiting for them, ignoring errors closing them. As in
  // abortPipeline(), they are closed a microtask later, and a result of the
  // transforms that comes later is ignored.
  function interrupt(value) {
    const resolve = resolvePull;
    resolvePull = rejectPull = null;
    state = kDone;
    removeSignalListener();
    abort.abort(lazyDOMException('Aborted', 'AbortError'));
    PromisePrototypeThen(kResolvedPromise, closeUpstream);
    resolve(new IterResult(true, undefined));
    operations.flush();
    return PromiseResolve(new IterResult(true, value));
  }

  // Close the transforms and then the source, outermost first, without
  // waiting.
  function closeUpstream() {
    closeTransforms(false);
    pipelineSource.close();
  }

  // Close the transforms' iterators without waiting, outermost first: the
  // outermost layer, then the layer of each stateful transform, whether or
  // not the layers outside it would close it. Closing a layer again does
  // nothing.
  function closeTransforms(quiet) {
    if (iterator === pipelineSource) return;
    markPromiseAsHandled(closeAsyncIterator(iterator, quiet));
    for (let i = statefulLayers.length - 1; i >= 0; i--) {
      const layer = statefulLayers[i];
      if (layer !== iterator) {
        markPromiseAsHandled(closeAsyncIterator(layer, quiet));
      }
    }
  }

  // The end of the pipeline, for an error: what an async generator would do
  // in its `catch` block, then `finally`.
  function failed(error) {
    state = kDone;
    removeSignalListener();
    abort.abort(error);
  }

  // What a pull settles with, given the result of the transforms: a result,
  // or a promise for one, or it throws. The pipeline is done if it throws or
  // the result is done.
  function handleResult(result) {
    if ((typeof result !== 'object' && typeof result !== 'function') ||
        result === null) {
      throw new ERR_INVALID_RETURN_VALUE(
        'an object', 'iterator.next()', result);
    }
    if (result.done) {
      // A transform can abort while completing without producing a final
      // batch, for example when an async flush resolves to null. In that
      // case there is no batch with which to observe the abort.
      abort.throwIfAborted();
      state = kDone;
      removeSignalListener();
      return new IterResult(true, undefined);
    }
    if (abort.aborted) {
      const error = abort.reason;
      // Like for await when its body throws: close the transforms first.
      return PromisePrototypeThen(
        closeAsyncIterator(iterator, true), () => { throw error; });
    }
    return new IterResult(false, result.value);
  }

  function onResult(result) {
    const resolve = resolvePull;
    if (resolve === null) return;  // Settled by an abort.
    const reject = rejectPull;
    let settled;
    try {
      settled = handleResult(result);
    } catch (error) {
      onError(error);
      return;
    }
    if (isPromise(settled)) {
      PromisePrototypeThen(settled, undefined, (error) => {
        if (rejectPull === reject) onError(error);
      });
      return;
    }
    resolvePull = rejectPull = null;
    operations.settled();
    resolve(settled);
  }

  function onError(error) {
    const reject = rejectPull;
    if (reject === null) return;  // Settled by an abort.
    resolvePull = rejectPull = null;
    operations.settled();
    failed(error);
    reject(error);
  }

  // onResult() and onError() for a pull that is the promise of the reaction
  // to the transforms' result (see `interruptible`).
  function onDirectResult(result) {
    let settled;
    try {
      settled = handleResult(result);
    } catch (error) {
      return onDirectError(error);
    }
    if (isPromise(settled)) {
      return PromisePrototypeThen(settled, undefined, onDirectError);
    }
    operations.settled();
    return settled;
  }

  function onDirectError(error) {
    operations.settled();
    failed(error);
    throw error;
  }

  function doNext() {
    if (signalAborted && !consumerStopped) {
      operations.settled();
      return PromiseReject(getAbortReason(signal));
    }
    if (state === kDone) {
      operations.settled();
      return PromiseResolve(new IterResult(true, undefined));
    }
    if (state === kStart) {
      state = kActive;
      abort = new PipelineAbort();
      pipelineSource = new PipelineSource(
        source, abort, !hasTransformObject(transforms));
      if (signal !== undefined) {
        signalAbortHandle = addAbortAlgorithm(signal, onSignalAbort, self);
      }
      try {
        if (transforms.length === 0) {
          iterator = pipelineSource;
        } else {
          iterator = createAsyncTransformLayers(
            pipelineSource, transforms, abort,
            statefulLayers)[SymbolAsyncIterator]();
        }
        nextMethod = iterator.next;
      } catch (error) {
        state = kDone;
        removeSignalListener();
        operations.settled();
        abort.abort(error);
        return PromiseReject(error);
      }
    }
    if (!interruptible) {
      let next;
      try {
        next = PromiseResolve(FunctionPrototypeCall(nextMethod, iterator));
      } catch (error) {
        operations.settled();
        failed(error);
        return PromiseReject(error);
      }
      return PromisePrototypeThen(next, onDirectResult, onDirectError);
    }
    // The pull is pending from now on: the signal can abort while the
    // transforms or the source are called.
    const promise = newPendingPromise();
    resolvePull = takeResolve();
    rejectPull = takeReject();
    let next;
    try {
      next = PromiseResolve(FunctionPrototypeCall(nextMethod, iterator));
    } catch (error) {
      onError(error);
      return promise;
    }
    PromisePrototypeThen(next, onResult, onError);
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
    removeSignalListener();
    return PromisePrototypeThen(
      closeAsyncIterator(iterator, false), () => {
        operations.settled();
        return result;
      }, (error) => {
        operations.settled();
        throw error;
      });
  }

  // throw() once the calls before it have settled: stop as return() would
  // then, ignoring errors closing the transforms and the source, and reject
  // with `error`.
  function doThrow(error) {
    consumerStopped = true;
    const hook = throwHook;
    throwHook = null;
    if (state !== kActive) {
      state = kDone;
      hook?.();
      operations.settled();
      return PromiseReject(error);
    }
    stop();
    state = kDone;
    removeSignalListener();
    const closed = closeAsyncIterator(iterator, true);
    hook?.();
    return PromisePrototypeThen(closed, () => {
      operations.settled();
      throw error;
    });
  }

  return self;
}

// =============================================================================
// Public API: pull() and pullSync()
// =============================================================================

/**
 * Create a sync pull-through pipeline with transforms.
 * @param {Iterable} source - The sync streamable source
 * @param {...Function} transforms - Variadic transforms
 * @returns {Iterable<Uint8Array[]>}
 */
function pullSync(source, ...transforms) {
  const normalized = fromSync(source);
  snapshotSyncTransforms(transforms);
  return {
    __proto__: null,
    *[SymbolIterator]() {
      yield* createSyncPipeline(normalized, transforms);
    },
  };
}

function snapshotSyncTransforms(transforms) {
  for (let i = 0; i < transforms.length; i++) {
    const transform = snapshotTransform(transforms[i]);
    if (transform === undefined) {
      throw new ERR_INVALID_ARG_TYPE(
        `transforms[${i}]`, ['Function', 'Object with transform()'],
        transforms[i]);
    }
    transforms[i] = transform;
  }
}

// The method of a broadcast or share consumer that a pipeline reading it
// calls with a function stopping the pipeline: see pullWithConsumerCleanup().
const kSetConsumerStop = Symbol('kSetConsumerStop');

/**
 * pullSync() for a consumer of a sync share: if the share is cancelled
 * without a reason, the consumer's pipelines are closed, as by return(), and
 * the transforms are not flushed (see kSetConsumerStop).
 * @param {Iterable<Uint8Array[]>} source - The consumer
 * @param {Array} transforms
 * @returns {Iterable<Uint8Array[]>}
 */
function pullSyncWithConsumerStop(source, transforms) {
  const normalized = fromSync(source);
  snapshotSyncTransforms(transforms);
  const stopState = { __proto__: null, stopped: false };
  const iterators = [];
  source[kSetConsumerStop](() => {
    stopState.stopped = true;
    for (let i = 0; i < iterators.length; i++) {
      try {
        iterators[i].return();
      } catch {
        // A pipeline that is running (the share was cancelled by one of its
        // transforms) ends when it next reads the consumer, without a flush.
      }
    }
  });
  return {
    __proto__: null,
    [SymbolIterator]() {
      const iterator = createSyncPipeline(normalized, transforms, stopState);
      ArrayPrototypePush(iterators, iterator);
      return iterator;
    },
  };
}

/**
 * Create an async pull-through pipeline with transforms.
 * @param {Iterable|AsyncIterable} source - The streamable source
 * @param {...(Function|object)} args - Transforms, with optional PullOptions
 *   as last argument
 * @returns {AsyncIterable<Uint8Array[]>}
 */
function pull(source, ...args) {
  const parsed = parsePullArgs(args);
  const { transforms } = parsed;
  const options = converters.PullOptions(parsed.options, {
    __proto__: null,
    context: 'options',
  });
  const { signal } = options;
  const normalized = from(source);

  return {
    __proto__: null,
    [SymbolAsyncIterator]() {
      // Without transforms or a signal, the pipeline is the source.
      if (transforms.length === 0 && signal === undefined) {
        return normalized[SymbolAsyncIterator]();
      }
      return createAsyncPipeline(normalized, transforms, signal);
    },
  };
}

function rethrow(error) {
  throw error;
}

// Keep ownership of a bonded consumer outside the transform pipeline so it can
// be detached even when the pipeline never starts or terminates early.
//
// A broadcast or share consumer has a [kSetConsumerStop](stop) method: the
// consumer calls `stop` when a cancel() without a reason ends it, and the
// pipeline then stops as when its return() is called, so that no transform
// is flushed: its transforms' signal aborts, a pending next() resolves with
// the end at once, and later next() calls report the end. A cancel() with a
// reason calls `stop(reason)`: the pipeline is then torn down as when its
// signal aborts, and the pending and later next() calls reject with it.
function pullWithConsumerCleanup(source, transforms, signal) {
  const sourceIterator = source[SymbolAsyncIterator]();
  const pipelineSource = {
    __proto__: null,
    [SymbolAsyncIterator]() {
      return sourceIterator;
    },
  };
  let sourceClosed = false;
  let abortHandler;

  // Stop the consumer: as by its return(), or, given an `error`, for an
  // error of the pipeline or an abort, which errors a push() writer with it
  // (kCancelConsumer). The consumer's own throw() is not used: it would wait
  // for its pending reads.
  function closeSource(withError, error) {
    if (sourceClosed) return;
    sourceClosed = true;
    if (abortHandler !== undefined) {
      removeAbortAlgorithm(signal, abortHandler);
    }
    if (withError && typeof sourceIterator[kCancelConsumer] === 'function') {
      sourceIterator[kCancelConsumer](error);
      return;
    }
    const close = sourceIterator.return;
    if (typeof close === 'function') {
      const result = FunctionPrototypeCall(close, sourceIterator);
      const cleanup = PromisePrototypeThen(
        PromiseResolve(result), undefined, undefined);
      markPromiseAsHandled(cleanup);
    }
  }

  if (isAborted(signal)) {
    closeSource(true, getAbortReason(signal));
    return createAbortedIterable(getAbortReason(signal));
  }

  const pipeline = signal === undefined ?
    pull(pipelineSource, ...transforms) :
    pull(pipelineSource, ...transforms, { __proto__: null, signal });

  if (signal !== undefined) {
    abortHandler = () => closeSource(true, getAbortReason(signal));
    addAbortAlgorithm(signal, abortHandler);
    if (isAborted(signal)) abortHandler();
  }

  function closeSourceForThrow() {
    closeSource(false);
  }

  // The pipelines created, whether the consumer has been stopped, and the
  // reason it was cancelled with, if any.
  const iterators = [];
  let stopped = false;
  let hasCancelReason = false;
  let cancelReason;
  if (typeof source[kSetConsumerStop] === 'function') {
    source[kSetConsumerStop]((reason) => {
      stopped = true;
      // The consumer has been detached already.
      sourceClosed = true;
      if (abortHandler !== undefined) {
        removeAbortAlgorithm(signal, abortHandler);
      }
      // A cancel with a reason stops the pipelines as a signal abort does:
      // their transforms' signal aborts with the reason, the stateful
      // transforms are closed, and the pending and later pulls reject with
      // it. Without a reason, they stop as by return().
      if (reason !== undefined) {
        hasCancelReason = true;
        cancelReason = reason;
      }
      for (let i = 0; i < iterators.length; i++) {
        if (hasCancelReason) {
          iterators[i][kAbortPipeline](reason);
        } else {
          markPromiseAsHandled(iterators[i].return());
        }
      }
    });
  }

  return {
    __proto__: null,
    [SymbolAsyncIterator]() {
      const iterator = pipeline[SymbolAsyncIterator]();
      ArrayPrototypePush(iterators, iterator);
      // The consumer is stopped when the pipeline's throw() runs.
      iterator[kSetThrowHook](closeSourceForThrow);
      return ObjectSetPrototypeOf({
        next(value) {
          if (stopped) {
            if (hasCancelReason) return PromiseReject(cancelReason);
            return PromiseResolve(new IterResult(true, undefined));
          }
          return PromisePrototypeThen(
            iterator.next(value),
            (result) => {
              if (result.done) closeSource(false);
              return result;
            },
            (error) => {
              closeSource(true, error);
              throw error;
            });
        },
        return(value) {
          // The pipeline is stopped first, as pull()'s return() stops it:
          // its transforms' signal aborts, a pending next() resolves with
          // the end at once and no transform is flushed. Then the writer is
          // cancelled, or the cursor detached.
          const result = iterator.return(value);
          closeSource(false);
          return result;
        },
        // Waits for the pending next() calls, as pull()'s throw() does, and
        // then stops the pipeline and the consumer as return() does. It
        // settles a reaction later, as next() does, so that the calls settle
        // in order.
        throw(error) {
          return PromisePrototypeThen(iterator.throw(error), undefined,
                                      rethrow);
        },
        [SymbolAsyncIterator]() {
          return this;
        },
      }, null);
    },
  };
}

// =============================================================================
// Public API: pipeTo() and pipeToSync()
// =============================================================================

/**
 * Write a sync source through transforms to a sync writer.
 * @param {Iterable<Uint8Array[]>} source
 * @param {...(Function|object)} args - Transforms, writer, and optional options
 * @returns {number} Total bytes written
 */
function pipeToSync(source, ...args) {
  const parsed = parsePipeToArgs(args, 'writeSync');
  const { transforms, writer } = parsed;
  const options = converters.PipeToSyncOptions(parsed.options, {
    __proto__: null,
    context: 'options',
  });
  const hasWritevSync = typeof writer.writevSync === 'function';
  // endSync() is optional: a writer without it is not closed.
  const endSync = writer.endSync;
  const hasEndSync = typeof endSync === 'function';

  // Normalize source and create pipeline
  const normalized = fromSync(source);
  const pipeline = transforms.length > 0 ?
    createSyncPipeline(normalized, transforms) :
    normalized;

  let totalBytes = 0;
  let closedSync = true;

  try {
    for (const batch of pipeline) {
      // Single chunk, the common case: no batch entry needed.
      if (batch.length === 1) {
        const chunk = batch[0];
        if (callWithByteView(chunk, writer.writeSync, writer) === false) {
          throwWriteRefused(writer);
        }
        totalBytes += TypedArrayPrototypeGetByteLength(chunk);
        continue;
      }
      if (!hasWritevSync) {
        // Chunks written one at a time: snapshot them without an object for
        // every chunk.
        const fixed = snapshotFixedBatch(batch);
        for (let i = 0; i < batch.length; i++) {
          const chunk = checkFixedBatchChunk(fixed, i);
          const accepted = writer.writeSync(chunk);
          checkFixedBatchChunk(fixed, i);
          if (accepted === false) {
            throwWriteRefused(writer);
          }
          totalBytes += fixed.byteLengths[i];
        }
        continue;
      }
      const entry = createBatchEntry(batch);
      if (hasWritevSync && batch.length > 1) {
        const accepted = writer.writevSync(validateBatchEntry(entry));
        validateBatchEntry(entry);
        if (accepted === false) {
          throwWriteRefused(writer);
        }
        totalBytes += entry.byteLength;
      } else {
        for (let i = 0; i < entry.views.length; i++) {
          const view = entry.views[i];
          const chunk = validateByteView(view);
          const accepted = writer.writeSync(chunk);
          validateByteView(view);
          if (accepted === false) {
            throwWriteRefused(writer);
          }
          totalBytes += view.byteLength;
        }
      }
    }

    if (!options.preventClose && hasEndSync) {
      closedSync = FunctionPrototypeCall(endSync, writer) >= 0;
      // A writer that stopped (e.g. was failed) cannot close: report why.
      if (!closedSync) throwStopReason(writer);
    }
  } catch (error) {
    if (!options.preventFail) {
      failOpenWriterQuietly(writer, error);
    }
    throw error;
  }

  // endSync() returning -1 only means that the writer cannot close
  // synchronously; every chunk was accepted. pipeToSync() never falls back to
  // the async end(), so report it. By default the writer is left as it is so
  // that the caller can still close it (e.g. with `await writer.end()`);
  // `failOnIncompleteClose` fails it instead, for callers that cannot.
  if (!closedSync) {
    const error = new ERR_INVALID_STATE.TypeError(
      'Writer could not be closed synchronously');
    if (options.failOnIncompleteClose && !options.preventFail) {
      failWriterQuietly(writer, error);
    }
    throw error;
  }

  return totalBytes;
}

// If the writer has stopped accepting data, throw the reason it stopped, as
// exposed by its signal. The signal is read only once a write or endSync()
// failed, so a writer that creates it lazily does not for a successful pipe.
function throwStopReason(writer) {
  const signal = writer.signal;
  if (isAbortSignal(signal) && isAborted(signal)) throw getAbortReason(signal);
}

// After a write was refused, and the writer has not stopped: throw a
// TypeError if it is closed (or closing), as its canWrite is null.
function throwIfWriterClosed(writer) {
  if (writer.canWrite === null) {
    throw new ERR_INVALID_STATE.TypeError('Writer is closed');
  }
}

// writeSync() or writevSync() returned false: the writer stopped, is
// closed, or its byte budget is exhausted.
function throwWriteRefused(writer) {
  throwStopReason(writer);
  throwIfWriterClosed(writer);
  throw new ERR_OUT_OF_RANGE(
    'write', 'within byte budget', 'budget exhausted');
}

// Call writer.fail(error) on a best-effort basis. The error that made the
// pipe fail is what the caller must see; an exception from fail() itself
// must not replace it.
function failWriterQuietly(writer, error) {
  try {
    writer.fail?.(error);
  } catch {
    // Ignored, see above.
  }
}

// failWriterQuietly(), for an error of the pipe: only a writer that is still
// open is failed. One that is closing (for example, because another producer
// called end()), closed or errored, as its canWrite of null says, is left as
// it is, so that the pipe does not interrupt its drain; the pipe still throws
// or rejects with the error. If reading canWrite throws, the writer is not
// failed.
function failOpenWriterQuietly(writer, error) {
  if (isWriterOpenQuietly(writer)) failWriterQuietly(writer, error);
}

// Whether the writer is not closed for writing: false if its canWrite is
// null, or if reading canWrite throws.
function isWriterOpenQuietly(writer) {
  try {
    return writer.canWrite !== null;
  } catch {
    return false;
  }
}

/**
 * Write an async source through transforms to a writer.
 * @param {AsyncIterable<Uint8Array[]>|Iterable<Uint8Array[]>} source
 * @param {...(Function|object)} args - Transforms, writer, and optional options
 * @returns {Promise<number>} Total bytes written
 */
async function pipeTo(source, ...args) {
  const parsed = parsePipeToArgs(args, 'write');
  const { transforms, writer } = parsed;
  const options = converters.PipeToOptions(parsed.options, {
    __proto__: null,
    context: 'options',
  });
  const { signal } = options;

  // Whether the writer was open when the pipe called endSync() or end(): it
  // is then closing because of the pipe, and an error after that (for
  // example, `signal` aborting during end()) still fails it.
  let closingForPipe = false;

  function failWriter(error) {
    if (options.preventFail) return;
    if (closingForPipe) {
      failWriterQuietly(writer, error);
    } else {
      failOpenWriterQuietly(writer, error);
    }
  }

  try {
    throwIfAborted(signal);
  } catch (error) {
    failWriter(error);
    throw error;
  }

  const hasWriteSync = typeof writer.writeSync === 'function';
  const normalized = from(source);
  // The options passed to every write(), writev() and end().
  const writeOptions = signal ? { __proto__: null, signal } : undefined;
  // Without transforms, whether `signal` has aborted the pipe: the batches
  // are then no longer read or written (see raceSignal()).
  const abortState = { __proto__: null, aborted: false };

  let totalBytes = 0;
  const hasWritev = typeof writer.writev === 'function';
  const hasWritevSync = typeof writer.writevSync === 'function';
  const hasEndSync = typeof writer.endSync === 'function';

  // Async fallback for writeBatch when sync write fails partway through.
  // Continues writing from batch[startIndex] using async write().
  async function writeBatchAsyncFallback(entry, startIndex) {
    for (let i = startIndex; i < entry.views.length; i++) {
      const view = entry.views[i];
      if (hasWriteSync) {
        const chunk = validateByteView(view);
        if (writer.writeSync(chunk)) {
          validateByteView(view);
          totalBytes += view.byteLength;
          continue;
        }
        validateByteView(view);
      }
      const result = writer.write(validateByteView(view), writeOptions);
      if (result !== undefined) {
        await result;
      }
      validateByteView(view);
      totalBytes += view.byteLength;
    }
  }

  // Write a FixedBatch with write(), for a writer without writeSync(),
  // starting at `index`: returns undefined if every write() returned
  // undefined, or a promise for writing the rest once one returns a
  // promise. A write() that returns undefined is not awaited.
  function writeFixedBatchAsync(fixed, index) {
    const { chunks } = fixed;
    for (let i = index; i < chunks.length; i++) {
      const result = writer.write(checkFixedBatchChunk(fixed, i), writeOptions);
      checkFixedBatchChunk(fixed, i);
      if (result !== undefined) {
        return PromisePrototypeThen(PromiseResolve(result), () => {
          checkFixedBatchChunk(fixed, i);
          totalBytes += fixed.byteLengths[i];
          return writeFixedBatchAsync(fixed, i + 1);
        });
      }
      totalBytes += fixed.byteLengths[i];
    }
  }

  // Write a single chunk with write(), for a writer without writeSync(),
  // as writeFixedBatchAsync() does, without a FixedBatch.
  function writeChunkAsync(chunk) {
    const byteLength = TypedArrayPrototypeGetByteLength(chunk);
    const result = writer.write(chunk, writeOptions);
    if (TypedArrayPrototypeGetByteLength(chunk) !== byteLength) {
      throwByteViewChanged();
    }
    if (result === undefined) {
      totalBytes += byteLength;
      return;
    }
    return PromisePrototypeThen(PromiseResolve(result), () => {
      if (TypedArrayPrototypeGetByteLength(chunk) !== byteLength) {
        throwByteViewChanged();
      }
      totalBytes += byteLength;
    });
  }

  // Write a FixedBatch with writeSync(), like the loop at the end of
  // writeBatch(), falling back to the async path for the rest of the batch.
  function writeFixedBatch(fixed) {
    const { chunks } = fixed;
    for (let i = 0; i < chunks.length; i++) {
      const chunk = checkFixedBatchChunk(fixed, i);
      if (!writer.writeSync(chunk)) {
        checkFixedBatchChunk(fixed, i);
        return writeBatchAsyncFallback(fixedBatchToEntry(fixed), i);
      }
      checkFixedBatchChunk(fixed, i);
      totalBytes += fixed.byteLengths[i];
    }
  }

  // Write the batches of a sync source as the for await...of loop below
  // does, reading them synchronously when possible: an error reading a
  // batch ends the loop, and an error writing one closes the source first,
  // ignoring errors closing it.
  async function pipeSyncSource(iterator) {
    for (;;) {
      if (abortState.aborted) return;
      let batch = iterator[kNextSyncBatch]();
      if (batch === undefined) {
        const result = await iterator.next();
        if (result.done || abortState.aborted) return;
        batch = result.value;
      } else if (batch === null) {
        return;
      }
      try {
        const p = writeBatch(batch);
        if (p) await p;
      } catch (error) {
        if (!abortState.aborted) {
          try {
            await iterator.return();
          } catch {
            // The error writing the batch is thrown.
          }
        }
        throw error;
      }
    }
  }

  // Write the batches of a source read with next(), as the for await...of
  // loop below does, stopping once `signal` aborts. A from() source is read
  // with kNextUncancellable: on an abort, raceSignal() rejects and closes
  // the source at once, and a read still pending is ignored.
  async function pipeSourceWithSignal(iterator) {
    const uncancellable = iterator[kNextUncancellable] !== undefined;
    for (;;) {
      const result = await (uncancellable ?
        iterator[kNextUncancellable](true) : iterator.next());
      if (result.done || abortState.aborted) return;
      try {
        const p = writeBatch(result.value);
        if (p) await p;
      } catch (error) {
        if (!abortState.aborted) {
          try {
            await iterator.return();
          } catch {
            // The error writing the batch is thrown.
          }
        }
        throw error;
      }
    }
  }

  // Write the batches of an async source as the for await...of loop below
  // does. Nothing cancels the normalization while a batch is read: return()
  // is only called after an error writing one.
  async function pipeAsyncSource(iterator) {
    for (;;) {
      const result = await iterator[kNextUncancellable]();
      if (result.done) return;
      try {
        const p = writeBatch(result.value);
        if (p) await p;
      } catch (error) {
        try {
          await iterator.return();
        } catch {
          // The error writing the batch is thrown.
        }
        throw error;
      }
    }
  }

  // Write a batch using try-fallback: sync first, async if needed.
  // Returns undefined on sync success, or a Promise when async fallback
  // is required. Callers must check: const p = writeBatch(b); if (p) await p;
  function writeBatch(batch) {
    // A writer with only write() (and writev(), used for batches of several
    // chunks): no batch entry.
    if (!hasWriteSync && (!hasWritev || batch.length === 1)) {
      if (batch.length === 1) return writeChunkAsync(batch[0]);
      return writeFixedBatchAsync(snapshotFixedBatch(batch), 0);
    }
    // Single chunk, the common case: check the view around writeSync()
    // without allocating a batch entry, and create one only to fall back to
    // the async path.
    if (batch.length === 1 && hasWriteSync) {
      const chunk = batch[0];
      if (callWithByteView(chunk, writer.writeSync, writer)) {
        totalBytes += TypedArrayPrototypeGetByteLength(chunk);
        return;
      }
      return writeBatchAsyncFallback(createBatchEntry(batch), 0);
    }
    if (!hasWritev && hasWriteSync) {
      return writeFixedBatch(snapshotFixedBatch(batch));
    }
    const entry = createBatchEntry(batch);
    if (hasWritev && batch.length > 1) {
      if (!hasWritevSync ||
          !writer.writevSync(validateBatchEntry(entry))) {
        validateBatchEntry(entry);
        const writevResult = writer.writev(
          validateBatchEntry(entry), writeOptions);
        if (writevResult === undefined) {
          validateBatchEntry(entry);
          totalBytes += entry.byteLength;
          return;
        }
        return PromisePrototypeThen(PromiseResolve(writevResult), () => {
          validateBatchEntry(entry);
          totalBytes += entry.byteLength;
        });
      }
      validateBatchEntry(entry);
      totalBytes += entry.byteLength;
      return;
    }
    for (let i = 0; i < entry.views.length; i++) {
      const view = entry.views[i];
      const chunk = validateByteView(view);
      if (!hasWriteSync || !writer.writeSync(chunk)) {
        if (hasWriteSync) validateByteView(view);
        // Sync path failed at index i - fall back to async for the rest.
        return writeBatchAsyncFallback(entry, i);
      }
      validateByteView(view);
      totalBytes += view.byteLength;
    }
  }

  try {
    if (transforms.length === 0) {
      // Fast path: no transforms - iterate normalized source directly
      if (signal) {
        // Batches are read synchronously when possible, as without a signal,
        // otherwise as pipeSourceWithSignal() says.
        const iterator = normalized[SymbolAsyncIterator]();
        await raceSignal(iterator, signal, abortState,
                         iterator[kNextSyncBatch] !== undefined ?
                           pipeSyncSource : pipeSourceWithSignal);
      } else if (normalized[kNextSyncBatch] !== undefined) {
        await pipeSyncSource(normalized);
      } else if (normalized[kNextUncancellable] !== undefined) {
        await pipeAsyncSource(normalized);
      } else {
        for await (const batch of normalized) {
          const p = writeBatch(batch);
          if (p) await p;
        }
      }
    } else {
      const pipeline = createAsyncPipeline(
        normalized, transforms, signal, signal !== undefined);

      if (signal) {
        // The pipeline rejects its pending pull when `signal` aborts.
        for await (const batch of pipeline) {
          if (isAborted(signal)) throw getAbortReason(signal);
          const p = writeBatch(batch);
          if (p) await p;
        }
      } else {
        for await (const batch of pipeline) {
          const p = writeBatch(batch);
          if (p) await p;
        }
      }
    }

    if (!options.preventClose) {
      closingForPipe = isWriterOpenQuietly(writer);
      if (!hasEndSync || writer.endSync() < 0) {
        await writer.end?.(writeOptions);
      }
    }
  } catch (error) {
    failWriter(error);
    throw error;
  }

  return totalBytes;
}

module.exports = {
  kCancelConsumer,
  kSetConsumerStop,
  pipeTo,
  pipeToSync,
  pull,
  pullSync,
  pullSyncWithConsumerStop,
  pullWithConsumerCleanup,
  snapshotSyncTransforms,
};
