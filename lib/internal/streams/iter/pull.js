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
  arrayBufferViewToUint8Array,
  from,
  fromSync,
  isSyncIterable,
  isAsyncIterable,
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
// Transform Output Flattening
// =============================================================================

/**
 * Flatten transform yield to Uint8Array chunks (sync).
 * @yields {Uint8Array}
 */
function* flattenTransformYieldSync(value) {
  if (isFixedUint8Array(value)) {
    yield value;
    return;
  }
  if (typeof value === 'string') {
    yield toUint8Array(value);
    return;
  }
  if (isAnyArrayBuffer(value)) {
    yield receiveBytes(value);
    return;
  }
  if (ArrayBufferIsView(value)) {
    yield arrayBufferViewToUint8Array(value);
    return;
  }
  // Must be Iterable<TransformYield>
  if (isSyncIterable(value)) {
    for (const item of value) {
      yield* flattenTransformYieldSync(item);
    }
    return;
  }
  throw new ERR_INVALID_ARG_TYPE(
    'value',
    ['Uint8Array', 'string', 'ArrayBuffer', 'ArrayBufferView', 'Iterable'],
    value);
}

/**
 * Flatten transform yield to Uint8Array chunks (async).
 * @yields {Uint8Array}
 */
async function* flattenTransformYieldAsync(value) {
  if (isFixedUint8Array(value)) {
    yield value;
    return;
  }
  if (typeof value === 'string') {
    yield toUint8Array(value);
    return;
  }
  if (isAnyArrayBuffer(value)) {
    yield receiveBytes(value);
    return;
  }
  if (ArrayBufferIsView(value)) {
    yield arrayBufferViewToUint8Array(value);
    return;
  }
  // Check for async iterable first
  if (isAsyncIterable(value)) {
    for await (const item of value) {
      yield* flattenTransformYieldAsync(item);
    }
    return;
  }
  // Must be sync Iterable<TransformYield>, no nested async iterables
  if (isSyncIterable(value)) {
    for (const item of value) {
      yield* flattenTransformYieldSync(item);
    }
    return;
  }
  throw new ERR_INVALID_ARG_TYPE(
    'value',
    ['Uint8Array', 'string', 'ArrayBuffer', 'ArrayBufferView',
     'Iterable', 'AsyncIterable'],
    value);
}

/**
 * Process transform result (sync).
 * @yields {Uint8Array[]}
 */
function* processTransformResultSync(result) {
  if (result === null) {
    return;
  }
  // Single Uint8Array -> wrap as batch
  if (isFixedUint8Array(result)) {
    yield [result];
    return;
  }
  // String -> UTF-8 encode and wrap as batch
  if (typeof result === 'string') {
    yield [toUint8Array(result)];
    return;
  }
  // ArrayBuffer / ArrayBufferView -> convert and wrap
  if (isAnyArrayBuffer(result)) {
    yield [receiveBytes(result)];
    return;
  }
  if (ArrayBufferIsView(result)) {
    yield [arrayBufferViewToUint8Array(result)];
    return;
  }
  // Uint8Array[] batch
  if (isUint8ArrayBatch(result)) {
    if (result.length > 0) {
      yield result;
    }
    return;
  }
  // Iterable or Generator
  if (isSyncIterable(result)) {
    const batch = [];
    for (const item of result) {
      for (const chunk of flattenTransformYieldSync(item)) {
        batch[batch.length] = chunk;
      }
    }
    if (batch.length > 0) {
      yield batch;
    }
    return;
  }
  throw new ERR_INVALID_ARG_TYPE(
    'result',
    ['null', 'Uint8Array', 'string', 'ArrayBuffer',
     'ArrayBufferView', 'Array', 'Iterable'],
    result);
}

/**
 * Append normalized transform result batches to an array (sync).
 * @param {Array<Uint8Array[]>} target
 * @param {*} result
 */
function appendTransformResultSync(target, result) {
  if (result === null) {
    return;
  }
  if (isUint8ArrayBatch(result)) {
    if (result.length > 0) {
      target[target.length] = result;
    }
    return;
  }
  if (isFixedUint8Array(result)) {
    target[target.length] = [result];
    return;
  }
  if (typeof result === 'string') {
    target[target.length] = [toUint8Array(result)];
    return;
  }
  if (isAnyArrayBuffer(result)) {
    target[target.length] = [receiveBytes(result)];
    return;
  }
  if (ArrayBufferIsView(result)) {
    target[target.length] = [arrayBufferViewToUint8Array(result)];
    return;
  }
  for (const batch of processTransformResultSync(result)) {
    target[target.length] = batch;
  }
}

/**
 * Process transform result (async).
 * @yields {Uint8Array[]}
 */
async function* processTransformResultAsync(result) {
  // Handle Promise
  if (isPromise(result)) {
    const resolved = await result;
    yield* processTransformResultAsync(resolved);
    return;
  }
  if (result === null) {
    return;
  }
  // Single Uint8Array -> wrap as batch
  if (isFixedUint8Array(result)) {
    yield [result];
    return;
  }
  // String -> UTF-8 encode and wrap as batch
  if (typeof result === 'string') {
    yield [toUint8Array(result)];
    return;
  }
  // ArrayBuffer / ArrayBufferView -> convert and wrap
  if (isAnyArrayBuffer(result)) {
    yield [receiveBytes(result)];
    return;
  }
  if (ArrayBufferIsView(result)) {
    yield [arrayBufferViewToUint8Array(result)];
    return;
  }
  // Uint8Array[] batch
  if (isUint8ArrayBatch(result)) {
    if (result.length > 0) {
      yield result;
    }
    return;
  }
  // Check for async iterable/generator first
  if (isAsyncIterable(result)) {
    const batch = [];
    for await (const item of result) {
      if (isFixedUint8Array(item)) {
        batch[batch.length] = item;
        continue;
      }
      for await (const chunk of flattenTransformYieldAsync(item)) {
        batch[batch.length] = chunk;
      }
    }
    if (batch.length > 0) {
      yield batch;
    }
    return;
  }
  // Sync Iterable or Generator
  if (isSyncIterable(result)) {
    const batch = [];
    for (const item of result) {
      if (isFixedUint8Array(item)) {
        batch[batch.length] = item;
        continue;
      }
      // Note: This iteration is synchronous, since async iterables
      // may not be nested within sync iterables.
      for (const chunk of flattenTransformYieldSync(item)) {
        batch[batch.length] = chunk;
      }
    }
    if (batch.length > 0) {
      yield batch;
    }
    return;
  }
  throw new ERR_INVALID_ARG_TYPE(
    'result',
    ['null', 'Uint8Array', 'string', 'ArrayBuffer',
     'ArrayBufferView', 'Array', 'Iterable', 'AsyncIterable', 'Promise'],
    result);
}

/**
 * Append normalized transform result batches to an array (async).
 * @param {Array<Uint8Array[]>} target
 * @param {*} result
 * @returns {Promise<void>|undefined}
 */
function appendTransformResultAsync(target, result) {
  if (result === null) {
    return;
  }
  if (isUint8ArrayBatch(result)) {
    if (result.length > 0) {
      target[target.length] = result;
    }
    return;
  }
  if (isFixedUint8Array(result)) {
    target[target.length] = [result];
    return;
  }
  if (typeof result === 'string') {
    target[target.length] = [toUint8Array(result)];
    return;
  }
  if (isAnyArrayBuffer(result)) {
    target[target.length] = [receiveBytes(result)];
    return;
  }
  if (ArrayBufferIsView(result)) {
    target[target.length] = [arrayBufferViewToUint8Array(result)];
    return;
  }
  return appendTransformResultAsyncSlow(target, result);
}

async function appendTransformResultAsyncSlow(target, result) {
  for await (const batch of processTransformResultAsync(result)) {
    target[target.length] = batch;
  }
}

function normalizeTransformResultFast(result) {
  if (isUint8ArrayBatch(result)) {
    return result.length === 0 ? null : result;
  }
  if (isFixedUint8Array(result)) return [result];
  if (typeof result === 'string') return [toUint8Array(result)];
  if (isAnyArrayBuffer(result)) return [receiveBytes(result)];
  if (ArrayBufferIsView(result)) return [arrayBufferViewToUint8Array(result)];
}

// =============================================================================
// Sync Pipeline Implementation
// =============================================================================

/**
 * Apply a single stateless sync transform to a source.
 * @yields {Uint8Array[]}
 */
/**
 * Apply a fused run of stateless sync transforms.
 * @param {Iterable<Uint8Array[]>} source
 * @param {Array<Function>} run - Array of stateless transform functions
 * @yields {Uint8Array[]}
 */
function* applyFusedStatelessSyncTransforms(source, run) {
  for (const chunks of source) {
    let current = chunks;
    for (let i = 0; i < run.length; i++) {
      // Called with `this` undefined, so the run is not exposed.
      const fn = run[i];
      const result = fn(current);
      if (result === null) {
        current = null;
        break;
      }
      if (i === run.length - 1) {
        current = result;
        continue;
      }
      current = normalizeTransformResultFast(result);
      if (current === undefined) {
        const normalized = [];
        appendTransformResultSync(normalized, result);
        current = normalized.length === 0 ? null : normalized[0];
      }
      if (current === null) break;
    }
    if (current === null) continue;
    // Inline normalization with Uint8Array[] batch as the fast path,
    // matching the async pipeline's check order.
    if (isUint8ArrayBatch(current)) {
      if (current.length > 0) yield current;
    } else if (isFixedUint8Array(current)) {
      yield [current];
    } else if (typeof current === 'string') {
      yield [toUint8Array(current)];
    } else if (isAnyArrayBuffer(current)) {
      yield [receiveBytes(current)];
    } else if (ArrayBufferIsView(current)) {
      yield [arrayBufferViewToUint8Array(current)];
    } else {
      yield* processTransformResultSync(current);
    }
  }
  // Flush each transform after all upstream data, including data emitted by
  // earlier flushes, has been processed by that transform.
  let pending = [];
  for (let i = 0; i < run.length; i++) {
    const next = [];
    const fn = run[i];
    for (let j = 0; j < pending.length; j++) {
      appendTransformResultSync(next, fn(pending[j]));
    }
    appendTransformResultSync(next, fn(null));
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
function* withFlushSync(source) {
  yield* source;
  yield null;
}

function* applyStatefulSyncTransform(source, transform, receiver) {
  const output = FunctionPrototypeCall(
    transform, receiver, withFlushSync(source));
  for (const item of output) {
    if (item === null) continue;
    const batch = [];
    for (const chunk of flattenTransformYieldSync(item)) {
      batch[batch.length] = chunk;
    }
    if (batch.length > 0) {
      yield batch;
    }
  }
}

/**
 * Create a sync pipeline from source through transforms.
 * @yields {Uint8Array[]}
 */
function* createSyncPipeline(source, transforms) {
  let current = source;

  // Apply transforms - fuse consecutive stateless transforms into a single
  // generator layer to avoid unnecessary generator ticks.
  let statelessRun = [];

  for (let i = 0; i < transforms.length; i++) {
    const transform = transforms[i];
    if (isTransformObject(transform)) {
      if (statelessRun.length > 0) {
        current = applyFusedStatelessSyncTransforms(current, statelessRun);
        statelessRun = [];
      }
      current = applyStatefulSyncTransform(
        current, transform.transform, transform.receiver);
    } else {
      ArrayPrototypePush(statelessRun, transform);
    }
  }
  if (statelessRun.length > 0) {
    current = applyFusedStatelessSyncTransforms(current, statelessRun);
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
 * Normalize the output of a fused run of stateless transforms for a batch.
 * @yields {Uint8Array[]}
 */
async function* yieldFusedStatelessOutput(current) {
  if (isUint8ArrayBatch(current)) {
    if (current.length > 0) yield current;
  } else if (isFixedUint8Array(current)) {
    yield [current];
  } else if (typeof current === 'string') {
    yield [toUint8Array(current)];
  } else if (isAnyArrayBuffer(current)) {
    yield [receiveBytes(current)];
  } else if (ArrayBufferIsView(current)) {
    yield [arrayBufferViewToUint8Array(current)];
  } else {
    yield* processTransformResultAsync(current);
  }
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
  for (let i = index; i < run.length; i++) {
    if (i !== index) {
      const fn = run[i];
      result = fn(current, runOptions[i]);
    }
    if (isPromise(result)) result = await result;
    if (result === null) return;
    if (i === run.length - 1) {
      current = result;
      break;
    }
    current = normalizeTransformResultFast(result);
    if (current === undefined) {
      const normalized = [];
      const pendingResult = appendTransformResultAsync(normalized, result);
      if (pendingResult !== undefined) await pendingResult;
      current = normalized.length === 0 ? null : normalized[0];
    }
    if (current === null) return;
  }
  yield* yieldFusedStatelessOutput(current);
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
    for (let j = 0; j < pending.length; j++) {
      const pendingResult = appendTransformResultAsync(
        next,
        fn(pending[j], runOptions[i]));
      if (pendingResult !== undefined) {
        await pendingResult;
      }
    }
    const flushResult = appendTransformResultAsync(
      next,
      fn(null, runOptions[i]));
    if (flushResult !== undefined) {
      await flushResult;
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
      if (result === null) return null;
      if (i === run.length - 1) {
        current = result;
        break;
      }
      current = normalizeTransformResultFast(result);
      if (current === undefined) {
        delegate = continueFusedStatelessBatch(run, i, result, runOptions);
        return kDelegated;
      }
      if (current === null) return null;
    }
    if (isUint8ArrayBatch(current)) {
      return current.length > 0 ? current : null;
    }
    if (isFixedUint8Array(current)) return [current];
    if (typeof current === 'string') return [toUint8Array(current)];
    if (isAnyArrayBuffer(current)) return [receiveBytes(current)];
    if (ArrayBufferIsView(current)) {
      return [arrayBufferViewToUint8Array(current)];
    }
    delegate = processTransformResultAsync(current);
    return kDelegated;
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
 * yield* does.
 * @param {AsyncIterable<Uint8Array[]>} source
 * @returns {AsyncIterator<Uint8Array[]|null>}
 */
function createFlushSource(source) {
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

// Iterate the output of a stateful transform as for await does, for outputs
// that are not async iterables: see createStatefulTransformIterator().
async function* yieldStatefulOutput(output) {
  for await (const item of output) {
    if (item === null) continue;
    // Fast path: item is already a Uint8Array[] batch (e.g. compression transforms)
    if (isUint8ArrayBatch(item)) {
      if (item.length > 0) {
        yield item;
      }
      continue;
    }
    // Fast path: single Uint8Array
    if (isFixedUint8Array(item)) {
      yield [item];
      continue;
    }
    // Slow path: flatten arbitrary transform yield
    const batch = [];
    for await (const chunk of flattenTransformYieldAsync(item)) {
      batch[batch.length] = chunk;
    }
    if (batch.length > 0) {
      yield batch;
    }
  }
}

/**
 * A stateful transform applied to `source`: what an async generator doing
 * `for await (const item of output)` over the transform's output would
 * yield, written out by hand, as it runs for every batch. The transform is
 * called on the first next(), with createFlushSource(source), or with
 * `source` itself for a validated transform (e.g. compression), whose
 * output needs no normalization. An output that is not an async iterable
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
    // Slow path: flatten arbitrary transform yield. An error doing so
    // closes the output, as for await does when its body throws.
    return PromisePrototypeThen(flattenItem(item), (batch) => {
      return batch.length > 0 ? new IterResult(false, batch) : pull();
    }, (error) => {
      state = kDone;
      return PromisePrototypeThen(closeAsyncIterator(iterator, true), () => {
        throw error;
      });
    });
  }

  async function flattenItem(item) {
    const batch = [];
    for await (const chunk of flattenTransformYieldAsync(item)) {
      batch[batch.length] = chunk;
    }
    return batch;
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
            validated ? source : createFlushSource(source), options);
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

  // Whether the source is read with kNextUncancellable (known once it has
  // been read).
  get uncancellable() {
    return this.#uncancellable && this.#iterator !== null;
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
 * @returns {AsyncIterable<Uint8Array[]>}
 */
function createAsyncTransformLayers(normalized, transforms, abort) {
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
 * later pulls report the end.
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
  // The settling functions of the pending pull, if any. The operation queue
  // runs one pull at a time.
  let resolvePull = null;
  let rejectPull = null;
  // See stop().
  let closeWithoutWaiting = false;
  const operations = createOperationQueue();

  const self = ObjectSetPrototypeOf({
    next() { return operations.run(doNext); },
    return(value) {
      stop(lazyDOMException('Aborted', 'AbortError'));
      return operations.run(doReturn, value);
    },
    throw(error) {
      stop(error);
      return operations.run(doThrow, error);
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
  function abortPipeline(reason, closeTransforms) {
    state = kDone;
    removeSignalListener();
    abort.abort(reason);
    const reject = rejectPull;
    resolvePull = rejectPull = null;
    PromisePrototypeThen(kResolvedPromise, () => {
      pipelineSource.close();
      if (reject !== null) {
        operations.settled();
        reject(reason);
      }
      if (closeTransforms) {
        markPromiseAsHandled(closeAsyncIterator(iterator, true));
      }
    });
  }

  // The consumer stops early: abort the pipeline at once, so that the
  // transforms see their signal aborted before they are closed and a pending
  // pull rejects; doReturn() or doThrow() then closes the transforms.
  function stop(reason) {
    if (state !== kActive) return;
    if (rejectPull !== null) {
      abortPipeline(reason, false);
      state = kActive;
      // The pending pull is waiting for a read of the source that is now
      // ignored, and with uncancellable reads nothing settles that read
      // early: closing the transforms would wait for it, as a transform
      // layer's return() waits for its pending next(). The transforms are
      // all stateless then (see PipelineSource), so nothing but stream/iter
      // code waits for them, and doReturn() / doThrow() close them without
      // waiting. The source has already been closed.
      closeWithoutWaiting = pipelineSource.uncancellable;
    } else {
      abort.abort(reason);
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
    if (signalAborted) {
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
            pipelineSource, transforms, abort)[SymbolAsyncIterator]();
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
    if (closeWithoutWaiting) {
      markPromiseAsHandled(closeAsyncIterator(iterator, false));
      operations.settled();
      return PromiseResolve(result);
    }
    return PromisePrototypeThen(
      closeAsyncIterator(iterator, false), () => {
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
    state = kDone;
    removeSignalListener();
    if (closeWithoutWaiting) {
      markPromiseAsHandled(closeAsyncIterator(iterator, true));
      operations.settled();
      return PromiseReject(error);
    }
    return PromisePrototypeThen(
      closeAsyncIterator(iterator, true), () => {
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
    *[SymbolIterator]() {
      yield* createSyncPipeline(normalized, transforms);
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

// Keep ownership of a bonded consumer outside the transform pipeline so it can
// be detached even when the pipeline never starts or terminates early.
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

  function closeSource(method, value) {
    if (sourceClosed) return;
    sourceClosed = true;
    if (abortHandler !== undefined) {
      removeAbortAlgorithm(signal, abortHandler);
    }
    const close = sourceIterator[method] ?? sourceIterator.return;
    if (typeof close === 'function') {
      const result = FunctionPrototypeCall(close, sourceIterator, value);
      const cleanup = PromisePrototypeThen(
        PromiseResolve(result), undefined, undefined);
      markPromiseAsHandled(cleanup);
    }
  }

  if (isAborted(signal)) {
    closeSource('throw', getAbortReason(signal));
    return {
      __proto__: null,
      // eslint-disable-next-line require-yield
      async *[SymbolAsyncIterator]() {
        throw getAbortReason(signal);
      },
    };
  }

  const pipeline = signal === undefined ?
    pull(pipelineSource, ...transforms) :
    pull(pipelineSource, ...transforms, { __proto__: null, signal });

  if (signal !== undefined) {
    abortHandler = () => closeSource('throw', getAbortReason(signal));
    addAbortAlgorithm(signal, abortHandler);
    if (isAborted(signal)) abortHandler();
  }

  return {
    __proto__: null,
    [SymbolAsyncIterator]() {
      const iterator = pipeline[SymbolAsyncIterator]();
      return ObjectSetPrototypeOf({
        next(value) {
          return PromisePrototypeThen(
            iterator.next(value),
            (result) => {
              if (result.done) closeSource('return');
              return result;
            },
            (error) => {
              closeSource('throw', error);
              throw error;
            });
        },
        return(value) {
          closeSource('return', value);
          return iterator.return(value);
        },
        throw(error) {
          closeSource('throw', error);
          return iterator.throw(error);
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
      failWriterQuietly(writer, error);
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
  pipeTo,
  pipeToSync,
  pull,
  pullSync,
  pullWithConsumerCleanup,
};
