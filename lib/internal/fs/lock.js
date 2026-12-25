'use strict';

const {
  PromisePrototypeThen,
  PromiseWithResolvers,
  SafeWeakMap,
  SymbolAsyncDispose,
  SymbolDispose,
} = primordials;

const {
  AbortError,
  UVException,
} = require('internal/errors');
const { addAbortAlgorithmDisposable } = require('internal/events/abort_listener');
const { getAbortReason, isAborted } = require('internal/util');
const {
  validateAbortSignal,
  validateObject,
  validateOneOf,
} = require('internal/validators');

const binding = internalBinding('fs');
const { FileLockWaiter } = binding;

/**
 * @param {{ mode?: 'exclusive' | 'shared' } | undefined} options
 * @returns {boolean} true for an exclusive lock, false for a shared one
 */
function isExclusive(options) {
  if (options === undefined) return true;
  validateObject(options, 'options');
  const { mode = 'exclusive' } = options;
  validateOneOf(mode, 'options.mode', ['exclusive', 'shared']);
  return mode === 'exclusive';
}

/**
 * Tries to lock `fd` at once. If another open file holds a conflicting lock,
 * starts waiting on a separate thread instead, and calls `callback(err)` once
 * the wait ends. Throws if the first attempt fails with an error.
 * @param {number} fd
 * @param {boolean} exclusive
 * @param {(err: Error | null) => void} callback
 * @returns {true | FileLockWaiter} true if the lock is already held.
 */
function acquire(fd, exclusive, callback) {
  if (binding.tryLock(fd, exclusive)) return true;

  const waiter = new FileLockWaiter();
  const { promise, resolve } = PromiseWithResolvers();
  // Settles when the thread is done, even if the request was cancelled.
  waiter.settled = promise;
  waiter.cancelled = false;
  waiter.oncomplete = (status) => {
    resolve();
    if (waiter.cancelled) return;
    callback(status === 0 ? null : new UVException({ errno: status, syscall: 'lock' }));
  };
  const err = waiter.start(fd, exclusive);
  if (err !== 0) {
    waiter.close();
    throw new UVException({ errno: err, syscall: 'lock' });
  }
  return waiter;
}

// Lock requests on one FileHandle run one at a time. An aborted wait can keep
// its thread blocked until the thread gets the lock and releases it again:
// always on Unix, and on Windows if the abort came before the thread started
// waiting. Until then, a later request on the same open file must not take
// the lock: the thread's release would drop it.
const handleStates = new SafeWeakMap();

function getHandleState(handle) {
  let state = handleStates.get(handle);
  if (state === undefined) {
    // tail: settles when the last request is done with the open file.
    // pending: requests that haven't settled yet.
    // queued: requests waiting for an earlier one, and not aborted.
    // waiter: the FileLockWaiter of the request that runs now, if any.
    // generation: changes whenever the lock held through the handle may
    // change, so a lock object can tell whether its lock is still held.
    state = {
      tail: undefined,
      pending: 0,
      queued: 0,
      waiter: undefined,
      generation: 0,
    };
    handleStates.set(handle, state);
  }
  return state;
}

/**
 * Creates the object that lock() and tryLock() resolve to. Its unlock() and
 * [Symbol.asyncDispose]() release the lock just taken, and do nothing once
 * that lock is gone: the handle was unlocked, locked again, or closed.
 * @param {import('internal/fs/promises').FileHandle} handle
 * @param {object} state
 * @returns {{ unlock(): Promise<void>, [Symbol.asyncDispose](): Promise<void> }}
 */
function createFileLock(handle, state) {
  const generation = state.generation;
  async function unlock() {
    if (handle.fd === -1 || state.generation !== generation) return;
    await handle.unlock();
  }
  return {
    unlock,
    [SymbolAsyncDispose]() {
      return unlock();
    },
  };
}

// The FileHandle functions below are named after the methods, because
// fsCall() uses the function name as the syscall of an EBADF error.

/**
 * @param {import('internal/fs/promises').FileHandle} handle
 * @param {{ mode?: 'exclusive' | 'shared', signal?: AbortSignal }} [options]
 * @returns {Promise<object>} A lock object, see createFileLock().
 */
function lock(handle, options) {
  const exclusive = isExclusive(options);
  const signal = options?.signal;
  if (signal !== undefined) validateAbortSignal(signal, 'options.signal');
  if (signal !== undefined && isAborted(signal)) {
    throw new AbortError(undefined, { cause: getAbortReason(signal) });
  }

  const state = getHandleState(handle);
  const previous = state.tail;
  const { promise: settled, resolve: settle } = PromiseWithResolvers();
  state.tail = settled;
  state.pending++;
  const onSettled = () => {
    state.pending--;
    if (state.tail === settled) state.tail = undefined;
    if (waiter !== undefined && state.waiter === waiter) state.waiter = undefined;
    settle();
  };

  const { promise, resolve, reject } = PromiseWithResolvers();
  let finished = false;
  let started = false;
  let waiter;
  let abortListener;
  const finish = (err) => {
    if (finished) return;
    finished = true;
    abortListener?.[SymbolDispose]();
    if (err) reject(err);
    else resolve(createFileLock(handle, state));
  };

  // Stops a wait whose request was aborted.
  const cancelWait = () => {
    waiter.cancelled = true;
    // The thread may have acquired the lock without reporting it yet.
    if (waiter.cancel()) binding.unlock(handle.fd);
    // Don't keep the process alive for a wait nobody is waiting for.
    if (state.queued === 0) waiter.unref();
  };

  const start = () => {
    // Aborted while an earlier request was still running.
    if (finished) return onSettled();
    started = true;
    if (previous !== undefined) state.queued--;
    // Locking again replaces any lock the handle holds, so an earlier lock
    // object must not release whatever this request ends up holding.
    state.generation++;
    let result;
    try {
      result = acquire(handle.fd, exclusive, finish);
    } catch (err) {
      finish(err);
      return onSettled();
    }
    if (result === true) {
      finish(null);
      return onSettled();
    }
    waiter = result;
    state.waiter = waiter;
    PromisePrototypeThen(waiter.settled, onSettled);
    // Aborted while the wait was being set up, for example by an async_hooks
    // init callback for the waiter.
    if (finished) cancelWait();
  };

  if (signal !== undefined) {
    abortListener = addAbortAlgorithmDisposable(signal, () => {
      if (waiter !== undefined && !waiter.cancelled) cancelWait();
      const queued = !started && previous !== undefined && !finished;
      finish(new AbortError(undefined, { cause: getAbortReason(signal) }));
      // Nothing is waiting for an aborted wait that runs ahead of this one
      // anymore.
      if (queued && --state.queued === 0 && state.waiter?.cancelled) {
        state.waiter.unref();
      }
    });
  }

  if (previous === undefined) {
    start();
  } else {
    state.queued++;
    // An aborted wait ahead of this request doesn't keep the process alive
    // on its own. This request needs it to.
    state.waiter?.ref();
    PromisePrototypeThen(previous, start);
  }
  return promise;
}

/**
 * @param {import('internal/fs/promises').FileHandle} handle
 * @param {{ mode?: 'exclusive' | 'shared' }} [options]
 * @returns {Promise<object | null>} A lock object, see createFileLock(), or
 *   null if another open file holds a conflicting lock.
 */
async function tryLock(handle, options) {
  const exclusive = isExclusive(options);
  const state = getHandleState(handle);
  // A pending lock() on this handle is waiting because another open file
  // holds the lock.
  if (state.pending > 0) return null;
  // Like lock(), this replaces any lock the handle holds, even if it fails.
  state.generation++;
  if (!binding.tryLock(handle.fd, exclusive)) return null;
  return createFileLock(handle, state);
}

/**
 * @param {import('internal/fs/promises').FileHandle} handle
 * @returns {Promise<void>}
 */
async function unlock(handle) {
  getHandleState(handle).generation++;
  binding.unlock(handle.fd);
}

module.exports = {
  acquire,
  isExclusive,
  lockFileHandle: lock,
  tryLockFileHandle: tryLock,
  unlockFileHandle: unlock,
};
