'use strict';

const {
  ArrayPrototypePush,
  Boolean,
  FunctionPrototypeCall,
  MathFloor,
  Number,
  NumberIsNaN,
  ObjectDefineProperty,
  ObjectKeys,
  Promise,
  PromisePrototypeThen,
  PromiseReject,
  PromiseResolve,
  PromiseWithResolvers,
  ReflectApply,
  Symbol,
} = primordials;

const {
  addAbortAlgorithm,
  getAbortReason,
  isAborted,
} = require('internal/util');

const {
  AbortController,
  AbortSignal,
  getControllerSignal,
  signalAbort,
} = require('internal/abort_controller');

const {
  AbortError,
  aggregateTwoErrors,
  codes: {
    ERR_ILLEGAL_CONSTRUCTOR,
    ERR_INCOMPATIBLE_OPTION_PAIR,
    ERR_MISSING_ARGS,
    ERR_OUT_OF_RANGE,
  },
} = require('internal/errors');
const {
  validateAbortSignal,
  validateInteger,
  validateObject,
  validateFunction,
  validateBoolean,
} = require('internal/validators');
const destroyImpl = require('internal/streams/destroy');
const { eos, finished } = require('internal/streams/end-of-stream');
const Stream = require('stream');

const kEmpty = Symbol('kEmpty');
const kEof = Symbol('kEof');

const {
  isPromise,
} = require('internal/util/types');


// Return native promises unchanged and normalize custom thenables exactly once.
// Capturing `then` avoids repeated getter access, while calling it with `value`
// as the receiver preserves thenables that depend on their `this` value.
function getThenablePromise(value) {
  if (isPromise(value)) {
    return value;
  }

  const valueType = typeof value;
  if ((valueType === 'object' && value !== null) || valueType === 'function') {
    const then = value.then;
    if (typeof then === 'function') {
      return PromiseResolve({
        __proto__: null,
        then(resolve, reject) {
          FunctionPrototypeCall(then, value, resolve, reject);
        },
      });
    }
  }

  return undefined;
}

function map(fn, options) {
  validateFunction(fn, 'fn');
  if (options != null) {
    validateObject(options, 'options');
  }
  if (options?.signal != null) {
    validateAbortSignal(options.signal, 'options.signal');
  }

  let concurrency = 1;
  if (options?.concurrency != null) {
    concurrency = MathFloor(options.concurrency);
  }

  let highWaterMark = concurrency - 1;
  if (options?.highWaterMark != null) {
    highWaterMark = MathFloor(options.highWaterMark);
  }

  validateInteger(concurrency, 'options.concurrency', 1);
  validateInteger(highWaterMark, 'options.highWaterMark', 0);

  highWaterMark += concurrency;

  return async function* map() {
    const signal = AbortSignal.any([options?.signal].filter(Boolean));
    const stream = this;
    const queue = [];
    const signalOpt = { signal };

    let next;
    let resume;
    let done = false;
    let cnt = 0;

    function onCatch() {
      done = true;
      afterItemProcessed();
    }

    function afterItemProcessed() {
      cnt -= 1;
      maybeResume();
    }

    function maybeResume() {
      if (
        resume &&
        !done &&
        cnt < concurrency &&
        queue.length < highWaterMark
      ) {
        resume();
        resume = null;
      }
    }

    async function pump() {
      try {
        for await (let val of stream) {
          if (done) {
            return;
          }

          if (isAborted(signal)) {
            throw new AbortError();
          }

          try {
            val = fn(val, signalOpt);

            if (val === kEmpty) {
              continue;
            }

            val = PromiseResolve(val);
          } catch (err) {
            val = PromiseReject(err);
          }

          cnt += 1;

          PromisePrototypeThen(val, afterItemProcessed, onCatch);

          queue.push(val);
          if (next) {
            next();
            next = null;
          }

          if (!done && (queue.length >= highWaterMark || cnt >= concurrency)) {
            await new Promise((resolve) => {
              resume = resolve;
            });
          }
        }
        queue.push(kEof);
      } catch (err) {
        const val = PromiseReject(err);
        PromisePrototypeThen(val, afterItemProcessed, onCatch);
        queue.push(val);
      } finally {
        done = true;
        if (next) {
          next();
          next = null;
        }
      }
    }

    pump();

    try {
      if (isAborted(signal)) {
        throw new AbortError();
      }

      while (true) {
        while (queue.length > 0) {
          const val = await queue[0];

          if (val === kEof) {
            return;
          }

          if (isAborted(signal)) {
            throw new AbortError();
          }

          if (val !== kEmpty) {
            yield val;
          }

          queue.shift();
          maybeResume();
        }

        await new Promise((resolve) => {
          next = resolve;
        });
      }
    } finally {
      done = true;
      if (resume) {
        resume();
        resume = null;
      }
      destroyImpl.destroyer(stream, null);
    }
  }.call(this);
}

function nowOrLater(fn, fn2, args) {
  const value = fn(...args);
  const promise = getThenablePromise(value);
  if (promise !== undefined) {
    return PromisePrototypeThen(promise, fn2);
  }
  return fn2(value);
}

async function some(fn, options = undefined) {
  const match = await findMatch.call(this, fn, options);
  return match !== undefined;
}

async function every(fn, options = undefined) {
  validateFunction(fn, 'fn');
  const everyFn = (...args) => {
    return nowOrLater(fn, (value) => !value, args);
  };
  const match = await findMatch.call(this, everyFn, options);
  return match === undefined;
}

async function find(fn, options) {
  const match = await findMatch.call(this, fn, options);
  return match?.value;
}

function findMatch(fn, options) {
  validateFunction(fn, 'fn');

  if (options != null) {
    validateObject(options, 'options');
  }
  const signal = options?.signal;
  if (signal != null) {
    validateAbortSignal(signal, 'options.signal');
  }

  const concurrency = MathFloor(options?.concurrency ?? 1);
  validateInteger(concurrency, 'options.concurrency', 1);

  const destroyOnReturn = options?.destroyOnReturn ?? true;
  validateBoolean(destroyOnReturn, 'options.destroyOnReturn');
  if (concurrency > 1 && !destroyOnReturn) {
    throw new ERR_INCOMPATIBLE_OPTION_PAIR('concurrency > 1', 'destroyOnReturn: false');
  }

  const ac = new AbortController();
  const predicateSignal = AbortSignal.any([ac.signal, signal].filter(Boolean));
  const predicateOptions = { signal: predicateSignal };

  // Concurrent predicates can settle out of order. Stop reading after any
  // match, but keep the lowest index after all active predicates settle.
  const stream = this;
  const { promise, resolve } = PromiseWithResolvers();
  let match;
  let error;
  let activeEvaluations = 0;
  let nextIndex = 0;
  let ended = false;
  let settled = false;
  let draining = false;

  function settle() {
    if (!settled) {
      settled = true;
      resolve();
    }
  }

  function fail(err) {
    if (settled) {
      return;
    }
    error = aggregateTwoErrors(error, err);
    destroyImpl.destroyer(stream, error);
    settle();
  }

  function maybeSettle() {
    if (activeEvaluations === 0 && (match !== undefined || ended)) {
      settle();
    }
  }

  function evaluationFinished(matches, chunk, index) {
    if (matches && (match === undefined || index < match.index)) {
      match = { __proto__: null, index, value: chunk };
    }
    activeEvaluations--;
    maybeSettle();

    if (!settled && match === undefined && !draining) {
      onReadable();
    }
  }

  function evaluationRejected(err) {
    activeEvaluations--;
    fail(err);
  }

  function evaluate(chunk, index) {
    activeEvaluations++;

    let matches;
    try {
      matches = fn(chunk, predicateOptions);
      const matchesPromise = getThenablePromise(matches);
      if (matchesPromise !== undefined) {
        PromisePrototypeThen(
          matchesPromise,
          (result) => evaluationFinished(result, chunk, index),
          evaluationRejected,
        );
        return;
      }
    } catch (err) {
      evaluationRejected(err);
      return;
    }
    evaluationFinished(matches, chunk, index);
  }

  function onReadable() {
    if (draining || settled || match !== undefined) {
      return;
    }

    draining = true;
    try {
      while (
        !settled &&
        match === undefined &&
        activeEvaluations < concurrency
      ) {
        if (signal?.aborted) {
          fail(new AbortError(undefined, { cause: signal.reason }));
          return;
        }

        const chunk = stream.destroyed ? null : stream.read();
        if (chunk === null) {
          return;
        }
        evaluate(chunk, nextIndex++);
      }
    } catch (err) {
      fail(err);
    } finally {
      draining = false;
    }
  }

  function onAbort() {
    fail(new AbortError(undefined, { cause: signal.reason }));
  }

  stream.on('readable', onReadable);

  const cleanup = eos(stream, { writable: false }, (err) => {
    if (settled) {
      return;
    }
    if (err) {
      fail(err);
      return;
    }
    ended = true;
    maybeSettle();
  });

  if (signal != null) {
    signal.addEventListener('abort', onAbort, { once: true });
    if (signal.aborted) {
      onAbort();
    }
  }

  return PromisePrototypeThen(promise, () => {
    stream.off('readable', onReadable);
    signal?.removeEventListener('abort', onAbort);
    ac.abort();

    if (
      (error || destroyOnReturn !== false) &&
      (error === undefined || stream._readableState.autoDestroy)
    ) {
      destroyImpl.destroyer(stream, error);
    } else {
      cleanup();
    }

    if (error) {
      return PromiseReject(error);
    }
    return match;
  });
}

async function forEach(fn, options) {
  validateFunction(fn, 'fn');
  const forEachFn = (...args) => {
    return nowOrLater(fn, () => false, args);
  };
  await findMatch.call(this, forEachFn, options);
}

function filter(fn, options) {
  validateFunction(fn, 'fn');
  async function filterFn(value, options) {
    if (await fn(value, options)) {
      return value;
    }
    return kEmpty;
  }
  return map.call(this, filterFn, options);
}

// Specific to provide better error to reduce since the argument is only
// missing if the stream has no items in it - but the code is still appropriate
class ReduceAwareErrMissingArgs extends ERR_MISSING_ARGS {
  constructor() {
    super('reduce');
    this.message = 'Reduce of an empty stream requires an initial value';
  }
}

async function reduce(reducer, initialValue, options) {
  validateFunction(reducer, 'reducer');
  if (options != null) {
    validateObject(options, 'options');
  }
  if (options?.signal != null) {
    validateAbortSignal(options.signal, 'options.signal');
  }

  let hasInitialValue = arguments.length > 1;
  if (isAborted(options?.signal)) {
    const err = new AbortError(undefined, { cause: getAbortReason(options.signal) });
    this.once('error', () => {}); // The error is already propagated
    await finished(this.destroy(err));
    throw err;
  }
  const ac = new AbortController();
  const signal = getControllerSignal(ac);
  if (options?.signal) {
    addAbortAlgorithm(options.signal, () => signalAbort(ac), this);
  }
  let gotAnyItemFromStream = false;
  try {
    for await (const value of this) {
      gotAnyItemFromStream = true;
      if (isAborted(options?.signal)) {
        throw new AbortError();
      }
      if (!hasInitialValue) {
        initialValue = value;
        hasInitialValue = true;
      } else {
        initialValue = await reducer(initialValue, value, { signal });
      }
    }
    if (!gotAnyItemFromStream && !hasInitialValue) {
      throw new ReduceAwareErrMissingArgs();
    }
  } finally {
    signalAbort(ac);
  }
  return initialValue;
}

async function toArray(options) {
  if (options != null) {
    validateObject(options, 'options');
  }
  if (options?.signal != null) {
    validateAbortSignal(options.signal, 'options.signal');
  }

  if (isAborted(options?.signal)) {
    const err = new AbortError(undefined, { cause: getAbortReason(options.signal) });
    this.once('error', () => {}); // The error is already propagated
    await finished(this.destroy(err));
    throw err;
  }

  const result = [];
  for await (const val of this) {
    if (isAborted(options?.signal)) {
      throw new AbortError(undefined, { cause: getAbortReason(options.signal) });
    }
    ArrayPrototypePush(result, val);
  }
  return result;
}

function flatMap(fn, options) {
  const values = map.call(this, fn, options);
  return async function* flatMap() {
    for await (const val of values) {
      yield* val;
    }
  }.call(this);
}

function toIntegerOrInfinity(number) {
  // We coerce here to align with the spec
  // https://github.com/tc39/proposal-iterator-helpers/issues/169
  number = Number(number);
  if (NumberIsNaN(number)) {
    return 0;
  }
  if (number < 0) {
    throw new ERR_OUT_OF_RANGE('number', '>= 0', number);
  }
  return number;
}

function drop(number, options = undefined) {
  if (options != null) {
    validateObject(options, 'options');
  }
  if (options?.signal != null) {
    validateAbortSignal(options.signal, 'options.signal');
  }

  number = toIntegerOrInfinity(number);
  return async function* drop() {
    if (isAborted(options?.signal)) {
      throw new AbortError();
    }
    for await (const val of this) {
      if (isAborted(options?.signal)) {
        throw new AbortError();
      }
      if (number-- <= 0) {
        yield val;
      }
    }
  }.call(this);
}

function take(number, options = undefined) {
  if (options != null) {
    validateObject(options, 'options');
  }
  if (options?.signal != null) {
    validateAbortSignal(options.signal, 'options.signal');
  }

  number = toIntegerOrInfinity(number);
  return async function* take() {
    if (isAborted(options?.signal)) {
      throw new AbortError();
    }
    for await (const val of this) {
      if (isAborted(options?.signal)) {
        throw new AbortError();
      }
      if (number-- > 0) {
        yield val;
      }

      // Don't get another item from iterator in case we reached the end
      if (number <= 0) {
        return;
      }
    }
  }.call(this);
}

const streamReturningOperators = {
  drop,
  filter,
  flatMap,
  map,
  take,
};

const promiseReturningOperators = {
  every,
  forEach,
  reduce,
  toArray,
  some,
  find,
};

const streamKeys = ObjectKeys(streamReturningOperators);
for (let i = 0; i < streamKeys.length; i++) {
  const key = streamKeys[i];
  const op = streamReturningOperators[key];
  function fn(...args) {
    if (new.target) {
      throw new ERR_ILLEGAL_CONSTRUCTOR();
    }
    return Stream.Readable.from(ReflectApply(op, this, args));
  }
  ObjectDefineProperty(fn, 'name', { __proto__: null, value: op.name });
  ObjectDefineProperty(fn, 'length', { __proto__: null, value: op.length });
  module.exports[key] = fn;
}

const promiseKeys = ObjectKeys(promiseReturningOperators);
for (let i = 0; i < promiseKeys.length; i++) {
  const key = promiseKeys[i];
  const op = promiseReturningOperators[key];
  function fn(...args) {
    if (new.target) {
      throw new ERR_ILLEGAL_CONSTRUCTOR();
    }
    return ReflectApply(op, this, args);
  }
  ObjectDefineProperty(fn, 'name', { __proto__: null, value: op.name });
  ObjectDefineProperty(fn, 'length', { __proto__: null, value: op.length });
  module.exports[key] = fn;
}
