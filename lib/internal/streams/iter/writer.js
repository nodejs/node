'use strict';

// TODO(@jasnell) Temporarily ignoring c8 coverage for this file while tests
// are still being developed.
/* c8 ignore start */

const {
  PromisePrototypeThen,
  PromiseReject,
  PromiseResolve,
  PromiseWithResolvers,
  SymbolAsyncDispose,
  SymbolDispose,
  TypedArrayPrototypeGetByteLength,
} = primordials;

const {
  drainableProtocol,
} = require('internal/streams/iter/types');

const {
  convertChunks,
  getWriterSignal,
  toWriterUint8Array,
} = require('internal/streams/iter/utils');

const {
  markPromiseAsHandled,
} = internalBinding('util');

const {
  addAbortAlgorithm,
  getAbortReason,
  kEmptyObject,
  lazyDOMException,
  removeAbortAlgorithm,
  throwIfAborted,
} = require('internal/util');

const {
  codes: {
    ERR_INVALID_STATE,
  },
} = require('internal/errors');

function getWriter(obj) {
  const {
    setDrainCallback,
    setStopSendingCallback,
    writeDesiredSize,
    writeEnded,
    writeChunks,
    resetStream,
    endWrite,
    nonWritableStream,
    initStreamingSource,
  } = obj;
  // TODO, if this is not an internal function,
  // the input should be checked for types
  let closed = false;
  let ending = false;
  let errored = false;
  let error = null;
  let totalBytesWritten = 0;
  // The wakeup of a write waiting for capacity.
  let drainWakeup = null;
  // The promise of the drainable protocol while the writer has no capacity:
  // see notifyDrainWaiters() and rejectDrainWaiters().
  let drainWaiters = null;
  let pendingWrite = null;
  let pendingEnd = null;

  // As for a push() writer: the drain waiters resolve with true once there
  // is capacity, and with false once the writer stops accepting data
  // without failing (end()).
  function notifyDrainWaiters(canWrite) {
    if (drainWaiters === null) return;
    const { resolve } = drainWaiters;
    drainWaiters = null;
    resolve(canWrite);
  }

  // The writer failed: the drain waiters reject. Nothing may be waiting for
  // the promise, so the rejection is marked as handled.
  function rejectDrainWaiters(reason) {
    if (drainWaiters === null) return;
    const { promise, reject } = drainWaiters;
    drainWaiters = null;
    markPromiseAsHandled(promise);
    reject(reason);
  }

  function raceWithSignal(promise, signal) {
    if (signal === undefined) return promise;
    throwIfAborted(signal);

    const deferred = PromiseWithResolvers();
    const onAbort = () => deferred.reject(getAbortReason(signal));
    addAbortAlgorithm(signal, onAbort);
    PromisePrototypeThen(
      promise,
      (value) => {
        removeAbortAlgorithm(signal, onAbort);
        deferred.resolve(value);
      },
      (reason) => {
        removeAbortAlgorithm(signal, onAbort);
        deferred.reject(reason);
      });
    return deferred.promise;
  }

  function waitForDrain(signal) {
    drainWakeup ??= PromiseWithResolvers();
    return raceWithSignal(drainWakeup.promise, signal);
  }

  // Drain callback - The implementation C++/js fires this when send buffer has space
  setDrainCallback(() => {
    if (drainWakeup) {
      drainWakeup.resolve(true);
      drainWakeup = null;
    }
    if (!closed && !ending && !errored && writeDesiredSize() > 0) {
      notifyDrainWaiters(true);
    }
  });

  setStopSendingCallback((reason) => {
    if (!closed && !errored) {
      errored = true;
      error = reason;
      if (drainWakeup != null) {
        markPromiseAsHandled(drainWakeup.promise);
        drainWakeup.reject(error);
        drainWakeup = null;
      }
      rejectDrainWaiters(error);
    }
  });

  // A note on backpressure handling: per the stream/iter spec, the default
  // backpressure policy for writers is strict. One async write may wait for
  // capacity; additional writes are rejected until it settles.

  function writeConvertedSync(chunk, token) {
    const isPending = pendingWrite === token && token !== undefined;
    // If the stream is closed, errored, or write-ended, we cannot accept
    // more data. Refuse the sync write.
    if (closed || errored || writeEnded() ||
        (ending && !isPending) ||
        (pendingWrite !== null && !isPending)) {
      return false;
    }
    const len = TypedArrayPrototypeGetByteLength(chunk);
    if (len === 0) return true;
    // Refuse the write only when there is no available capacity at
    // all. If we can write we allow the write even if the
    // chunk is larger than the remaining capacity -- the source
    // will accept the data into the underlying queues e.g. DataQueue and
    // UpdateWriteDesiredSize() will drop writeDesiredSize toward 0,
    // at which point the standard drain mechanism takes over.
    // This follows the iter-streams model where writes beyond the
    // budget succeed and backpressure applies to *subsequent* writes.
    if (writeDesiredSize() === 0) return false;
    const result = writeChunks([chunk]);
    if (result === undefined) return false;
    totalBytesWritten += len;
    return true;
  }

  function writeSync(chunk) {
    return writeConvertedSync(toWriterUint8Array(chunk));
  }

  function write(chunk, options = kEmptyObject) {
    let signal;
    // Argument conversion errors reject the returned promise, as Web IDL
    // requires for operations returning a promise.
    try {
      chunk = toWriterUint8Array(chunk);
      signal = getWriterSignal(options);
    } catch (err) {
      return PromiseReject(err);
    }
    return writeAsync(chunk, signal);
  }

  async function writeAsync(chunk, signal) {
    if (errored) throw error;
    if (closed || ending || writeEnded()) {
      throw new ERR_INVALID_STATE.TypeError('Writer is closed');
    }
    throwIfAborted(signal);

    if (writeConvertedSync(chunk)) return;
    await writeWhenDrained(chunk, writeConvertedSync, signal);
  }

  async function writeWhenDrained(chunks, writeConverted, signal) {
    if (pendingWrite !== null) {
      throw new ERR_INVALID_STATE.RangeError(
        'Backpressure violation: too many pending writes. ' +
        'Await each write() call to respect backpressure.');
    }
    if (writeDesiredSize() !== 0) {
      throw new ERR_INVALID_STATE('Stream write buffer is full');
    }

    const done = PromiseWithResolvers();
    const token = { __proto__: null, done };
    pendingWrite = token;
    try {
      while (true) {
        await waitForDrain(signal);
        if (errored) throw error;
        if (closed || writeEnded()) {
          throw new ERR_INVALID_STATE.TypeError('Writer is closed');
        }
        throwIfAborted(signal);
        if (writeConverted(chunks, token)) return;
        if (writeDesiredSize() !== 0) {
          throw new ERR_INVALID_STATE('Stream write buffer is full');
        }
      }
    } finally {
      if (pendingWrite === token) pendingWrite = null;
      done.resolve();
    }
  }

  function writevConvertedSync(chunks, token) {
    const isPending = pendingWrite === token && token !== undefined;
    if (closed || errored || writeEnded() ||
        (ending && !isPending) ||
        (pendingWrite !== null && !isPending)) {
      return false;
    }
    let len = 0;
    for (const c of chunks) len += TypedArrayPrototypeGetByteLength(c);
    if (len === 0) return true;
    if (writeDesiredSize() === 0) return false;
    const result = writeChunks(chunks);
    if (result === undefined) return false;
    totalBytesWritten += len;
    return true;
  }

  function writevSync(chunks) {
    return writevConvertedSync(convertChunks(chunks));
  }

  function writev(chunks, options = kEmptyObject) {
    let signal;
    // Argument conversion errors reject the returned promise, as Web IDL
    // requires for operations returning a promise.
    try {
      chunks = convertChunks(chunks);
      signal = getWriterSignal(options);
    } catch (err) {
      return PromiseReject(err);
    }
    return writevAsync(chunks, signal);
  }

  async function writevAsync(chunks, signal) {
    if (errored) throw error;
    if (closed || ending || writeEnded()) {
      throw new ERR_INVALID_STATE.TypeError('Writer is closed');
    }
    throwIfAborted(signal);

    if (writevConvertedSync(chunks)) return;
    await writeWhenDrained(chunks, writevConvertedSync, signal);
  }

  function endSync() {
    // Per the streams/iter spec, endSync and end follow a try-fallback
    // pattern. That is, callers should try endSync first and if it returns
    // -1, then they should call and await end(). This is a signal that sync
    // end is not currently possible. However, we always support sync end
    // here unless the stream is already errored.
    if (errored) return -1;

    // If we're already closed, just return the total bytes written.
    if (closed) return totalBytesWritten;

    // Accepted writes must settle before ending.
    if (ending || pendingWrite !== null || drainWakeup !== null) return -1;

    // Fantastic, we can end synchronously!
    endWrite();
    closed = true;
    notifyDrainWaiters(false);
    return totalBytesWritten;
  }

  function end(options = kEmptyObject) {
    let signal;
    // Argument conversion errors reject the returned promise, as Web IDL
    // requires for operations returning a promise.
    try {
      signal = getWriterSignal(options);
    } catch (err) {
      return PromiseReject(err);
    }
    return endAsync(signal);
  }

  async function endAsync(signal) {
    if (errored) throw error;
    if (closed) return totalBytesWritten;
    throwIfAborted(signal);

    // Per the streams/iter spec, endSync and end follow a try-fallback
    // pattern. That is, callers should try endSync first and if it returns
    // -1, then they should call and await end(). This is a signal that sync
    // end is not currently possible. However, we always support sync end
    // here unless the stream is already errored.
    // While the user should have already called endSync, we call it again
    // here to actually process the end request. At worst it's called twice.
    const n = endSync();

    // A return value of -1 indicates that endSync was not yet able to
    // process the end request, either because we are errored or because we
    // are awaiting drain. If we're errored, throw the error. If we're waiting
    // for drain, await it and then try ending again.

    if (n >= 0) return n;
    if (errored) throw error;

    if (pendingEnd === null) {
      ending = true;
      // The writer is closing: no more data can be written.
      notifyDrainWaiters(false);
      pendingEnd = finishEnd();
    }
    return raceWithSignal(pendingEnd, signal);
  }

  async function finishEnd() {
    if (pendingWrite !== null) {
      await pendingWrite.done.promise;
    }
    if (errored) throw error;

    if (drainWakeup !== null) {
      await drainWakeup.promise;
    }
    if (errored) throw error;

    if (!writeEnded()) endWrite();
    closed = true;
    ending = false;
    return totalBytesWritten;
  }

  function fail(reason) {
    if (closed || errored) return;
    // Without a reason, fail with an AbortError, as a push() writer does, so
    // that later writes and end() reject with an error.
    if (reason === undefined) {
      reason = lazyDOMException('This operation was aborted', 'AbortError');
    }
    errored = true;
    error = reason;
    resetStream(error);
    if (drainWakeup != null) {
      markPromiseAsHandled(drainWakeup.promise);
      drainWakeup.reject(error);
      drainWakeup = null;
    }
    rejectDrainWaiters(error);
  }

  const writer = {
    __proto__: null,
    get canWrite() {
      if (closed || ending || errored || writeEnded()) {
        return null;
      }
      return writeDesiredSize() > 0;
    },
    writeSync,
    write,
    writevSync,
    writev,
    endSync,
    end,
    fail,
    // As for a push() writer: null once canWrite is null (the writer is
    // closing, closed or errored), a promise resolved with true while there
    // is capacity, and otherwise a promise that resolves with true once
    // there is, with false if the writer is ended first, and rejects if it
    // fails first.
    [drainableProtocol]() {
      if (closed || ending || errored || writeEnded()) return null;
      if (writeDesiredSize() > 0) return PromiseResolve(true);
      drainWaiters ??= PromiseWithResolvers();
      return drainWaiters.promise;
    },
    [SymbolAsyncDispose]() {
      if (ending) return pendingEnd;
      if (!closed && !errored) fail();
      return PromiseResolve();
    },
    [SymbolDispose]() {
      if (!closed && !errored) fail();
    },
  };

  // Non-writable stream - return a pre-closed writer.
  // A remote unidirectional stream is read-only and has no writable
  // side. isLocal distinguishes locally-initiated (writable) from
  // remotely-initiated (read-only) uni streams.
  if (nonWritableStream() || writeEnded()) {
    closed = true;
    return writer;
  }

  // Initialize the outbound DataQueue for streaming writes
  initStreamingSource();
  return writer;
}

// ============================================================================

module.exports = {
  getWriter,
};

/* c8 ignore stop */
