'use strict';

const {
  FunctionPrototypeBind,
  FunctionPrototypeCall,
  SymbolDispose,
} = primordials;

const {
  addAbortAlgorithm,
  isAborted,
  removeAbortAlgorithm,
  kEmptyObject,
} = require('internal/util');
const {
  validateAbortSignal,
  validateFunction,
} = require('internal/validators');
const {
  codes: {
    ERR_INVALID_ARG_TYPE,
  },
} = require('internal/errors');

let queueMicrotask;
let eventTarget;
let isAbortSignal;

function lazyEventTarget() {
  eventTarget ??= require('internal/event_target');
  return eventTarget;
}

/**
 * @param {AbortSignal} signal
 * @param {EventListener} listener
 * @returns {Disposable}
 */
function addAbortListener(signal, listener) {
  if (signal === undefined) {
    throw new ERR_INVALID_ARG_TYPE('signal', 'AbortSignal', signal);
  }
  validateAbortSignal(signal, 'signal');
  validateFunction(listener, 'listener');

  let removeEventListener;
  if (isAborted(signal)) {
    queueMicrotask ??= require('internal/process/task_queues').queueMicrotask;
    let disposed = false;
    queueMicrotask(() => {
      if (disposed) return;
      const { Event, kIsBeingDispatched, kTarget, kTrustEvent } = lazyEventTarget();
      const event = new Event('abort', { [kTrustEvent]: true });
      event[kTarget] = signal;
      event[kIsBeingDispatched] = true;
      FunctionPrototypeCall(listener, signal, event);
      event[kIsBeingDispatched] = false;
    });
    removeEventListener = () => {
      disposed = true;
    };
  } else {
    isAbortSignal ??= require('internal/abort_controller').isAbortSignal;
    if (isAbortSignal(signal)) {
      // The listener is user code that receives the event, so it is an event
      // listener rather than an abort algorithm, but it is added without
      // going through the public addEventListener().
      const { addListener, removeListener } = lazyEventTarget();
      // TODO(atlowChemi) add { subscription: true } and return directly
      addListener(signal, 'abort', listener, true, false, false, false,
                  undefined, true);
      removeEventListener = FunctionPrototypeBind(removeListener, null, signal, 'abort', listener, false);
    } else {
      const handle = addAbortAlgorithm(signal, listener);
      removeEventListener = FunctionPrototypeBind(removeAbortAlgorithm, null, signal, handle);
    }
  }
  return {
    __proto__: kEmptyObject,
    [SymbolDispose]() {
      removeEventListener();
    },
  };
}

/**
 * Internal counterpart of addAbortListener(): runs `algorithm` once `signal`
 * aborts, as an abort algorithm rather than an 'abort' event listener, so that
 * it runs before any event listener and user code can't prevent it. If
 * `signal` is already aborted, `algorithm` runs in a microtask, as with
 * addAbortListener(). `algorithm` is called with no arguments. `signal` must
 * already be validated.
 * @param {AbortSignal} signal
 * @param {Function} algorithm
 * @returns {Disposable}
 */
function addAbortAlgorithmDisposable(signal, algorithm) {
  if (isAborted(signal)) {
    queueMicrotask ??= require('internal/process/task_queues').queueMicrotask;
    let disposed = false;
    queueMicrotask(() => {
      if (!disposed) algorithm();
    });
    return {
      __proto__: kEmptyObject,
      [SymbolDispose]() {
        disposed = true;
      },
    };
  }
  const handle = addAbortAlgorithm(signal, algorithm);
  return {
    __proto__: kEmptyObject,
    [SymbolDispose]() {
      removeAbortAlgorithm(signal, handle);
    },
  };
}

module.exports = {
  __proto__: kEmptyObject,
  addAbortAlgorithmDisposable,
  addAbortListener,
};
