'use strict';

// New Streams API - Share
//
// Pull-model multi-consumer streaming. Shares a single source among
// multiple consumers with explicit buffering.

const {
  ArrayPrototypePush,
  FunctionPrototypeCall,
  ObjectSetPrototypeOf,
  PromisePrototypeThen,
  PromiseReject,
  PromiseResolve,
  SafeSet,
  Symbol,
  SymbolAsyncIterator,
  SymbolDispose,
  SymbolIterator,
} = primordials;

const {
  getAbortReason,
  isAborted,
  removeAbortAlgorithm,
} = require('internal/util');

const {
  shareProtocol,
  shareSyncProtocol,
} = require('internal/streams/iter/types');

const {
  from,
  fromSync,
  isAsyncIterable,
  isSyncIterable,
  kNextSyncBatch,
} = require('internal/streams/iter/from');

const {
  kSetConsumerStop,
  pullSyncWithConsumerStop,
  pullWithConsumerCleanup,
  snapshotSyncTransforms,
} = require('internal/streams/iter/pull');

const {
  IterResult,
  PendingRequest,
  QueuedThrow,
  kMultiConsumerDefaultBudget,
  createAbortedIterable,
  createEntry,
  getProtocolMethod,
  getMinCursor,
  onSignalAbort,
  parsePullArgs,
  splitBatchEntry,
  validateBatchEntry,
  validateBudget,
  newPendingPromise,
  newResolveOnlyPromise,
  takeReject,
  takeResolve,
} = require('internal/streams/iter/utils');
const {
  converters,
} = require('internal/streams/iter/webidl');

const {
  RingBuffer,
} = require('internal/streams/iter/ringbuffer');

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
    ERR_INVALID_RETURN_VALUE,
    ERR_INVALID_STATE,
    ERR_OUT_OF_RANGE,
  },
} = require('internal/errors');

const { markPromiseAsHandled } = internalBinding('util');

// =============================================================================
// Async Share Implementation
// =============================================================================

const kNoShareError = Symbol('kNoShareError');
// Returned by #tryRead() when the consumer must wait for the source.
const kPull = Symbol('kPull');
const kSetFactorySignal = Symbol('kSetFactorySignal');

class ShareImpl {
  #source;
  #options;
  #buffer = new RingBuffer();
  #bufferStart = 0;
  #consumers = new SafeSet();
  #sourceIterator = null;
  #sourceExhausted = false;
  #sourceError = kNoShareError;
  #cancelled = false;
  #pulling = false;
  #pullWaiters = [];
  // While the source is read: the promise that every consumer waiting for
  // the read waits for, the function resolving it, and whether the batch
  // read is to be discarded ('drop-newest'). A cancellation resolves it at
  // once: racing the read with a promise settled by cancel() would add
  // reactions to that promise on every read, which would be kept until the
  // share is cancelled or collected.
  #pullDone = null;
  #resolvePull = null;
  #pullDiscard = false;
  // The afterPull() functions of the consumers whose next() waits for the
  // read (see #waitForRead()), called once it completes, in order: cheaper
  // than a reaction to #pullDone for each.
  #pullCallbacks = null;
  #cancelError = kNoShareError;
  // Whether cancel() was called without a reason after the source errored:
  // the consumers still read their buffered data, then reject with the error.
  #keepError = false;
  #cachedMinCursor = 0;
  #cachedMinCursorConsumers = 0;
  #abortHandler;
  /** Cumulative byte size of buffered entries */
  #bufferedBytes = 0;

  constructor(source, options) {
    this.#source = source;
    this.#options = options;
  }

  get consumerCount() {
    return this.#consumers.size;
  }

  [kSetFactorySignal](signal) {
    this.#abortHandler = () => this.cancel(getAbortReason(signal));
    onSignalAbort(signal, this.#abortHandler);
  }

  pull(...args) {
    const parsed = parsePullArgs(args);
    const { transforms } = parsed;
    const options = converters.PullOptions(parsed.options, {
      __proto__: null,
      context: 'options',
    });
    const { signal } = options;

    // A consumer of a cancelled share is not registered, reads no buffered
    // data and does not call any of the transforms.
    if (this.#cancelled) {
      return this.#createCancelledConsumer();
    }

    // Avoid registering a consumer that the pre-aborted pipeline will never
    // read or detach.
    if (isAborted(signal)) return createAbortedIterable(getAbortReason(signal));

    const rawConsumer = this.#createRawConsumer();

    if (transforms.length > 0 || signal) {
      return pullWithConsumerCleanup(rawConsumer, transforms, signal);
    }
    return rawConsumer;
  }

  // Its pulls reject with the reason given to cancel(), or the error the
  // source had failed with before a cancel() without a reason.
  #createCancelledConsumer() {
    const error = this.#keepError ? this.#sourceError : this.#cancelError;
    return {
      __proto__: null,
      [SymbolAsyncIterator]() {
        return ObjectSetPrototypeOf({
          next() {
            if (error !== kNoShareError) return PromiseReject(error);
            return PromiseResolve(new IterResult(true, undefined));
          },
          return() {
            return PromiseResolve(new IterResult(true, undefined));
          },
          throw(error) {
            return PromiseReject(error);
          },
        }, null);
      },
    };
  }

  #createRawConsumer() {
    const state = ObjectSetPrototypeOf({
      cursor: this.#bufferStart,
      resolve: null,
      reject: null,
      detached: false,
      error: kNoShareError,
      // Set by a pipeline of transforms reading the consumer (see
      // kSetConsumerStop).
      stop: null,
      // Created by #waitForRead() on first use.
      afterPull: undefined,
      // The last pending next() of the consumer, if it is waiting for the
      // source: the next one waits for it, as next() calls of an async
      // generator do.
      pendingNext: null,
      // The settling functions of the first pending next() call, those of
      // the calls after it (see #addRequest()), and the handlers of their
      // reads, created on first use.
      headResolve: null,
      headReject: null,
      requests: null,
      onReadResult: undefined,
      onReadError: undefined,
      // A throw() waiting for pendingNext, if any (see QueuedThrow).
      queuedThrow: null,
    }, null);

    this.#consumers.add(state);
    if (this.#consumers.size === 1) {
      this.#cachedMinCursor = state.cursor;
      this.#cachedMinCursorConsumers = 1;
    } else if (state.cursor === this.#cachedMinCursor) {
      this.#cachedMinCursorConsumers++;
    } else {
      this.#recomputeMinCursor();
    }
    const self = this;

    // A pending next() resolves with the end at once, without waiting for
    // the source. A pull of the source that it was waiting for still
    // completes, for the other consumers.
    function detach() {
      state.detached = true;
      state.resolve = null;
      state.reject = null;
      if (self.#deleteConsumer(state)) {
        self.#tryTrimBuffer();
      }
      self.#endReads(state);
    }

    // throw() once no read is pending: stop as return() does.
    function stopForThrow(error) {
      detach();
      state.error = kNoShareError;
      return PromiseReject(error);
    }

    return {
      __proto__: null,
      [kSetConsumerStop](stop) {
        state.stop = stop;
      },
      [SymbolAsyncIterator]() {
        // Read the consumer's next batch, or the end, if it can be read
        // now: returns kPull if it waits for the source.
        const readNow = () => {
          let result = self.#tryRead(state);
          // A sync source can be read at once, when there is room.
          while (result === kPull &&
                 self.#bufferedBytes < self.#options.budget &&
                 self.#pullSync()) {
            result = self.#tryRead(state);
          }
          return result;
        };
        // A read queued behind a pending next().
        const read = () => {
          let result;
          try {
            result = readNow();
          } catch (error) {
            return PromiseReject(error);
          }
          if (result !== kPull) return PromiseResolve(result);
          return self.#readAsyncLoop(state);
        };

        return ObjectSetPrototypeOf({
          next() {
            if (state.queuedThrow?.waiting) return state.queuedThrow.next();
            if (state.pendingNext !== null) {
              return self.#trackRead(
                state, PromisePrototypeThen(state.pendingNext, read, read));
            }
            // A read that finds data, or the end, settles at once; one that
            // waits for the source becomes pendingNext.
            let result;
            try {
              result = readNow();
            } catch (error) {
              return PromiseReject(error);
            }
            if (result !== kPull) return PromiseResolve(result);
            return self.#waitForRead(state);
          },

          // Later reads report the end, even if the source had failed.
          async return() {
            detach();
            state.error = kNoShareError;
            state.queuedThrow?.abandon();
            return new IterResult(true, undefined);
          },

          // Once the pending next() calls have settled, stops the consumer
          // as return() does, then rejects with `error`.
          throw(error) {
            if (state.queuedThrow?.waiting || state.pendingNext !== null) {
              state.queuedThrow ??= new QueuedThrow(stopForThrow);
              return state.queuedThrow.throw(error, state.pendingNext);
            }
            return stopForThrow(error);
          },
        }, null);
      },
    };
  }

  cancel(reason) {
    if (this.#cancelled) return;
    const hasReason = reason !== undefined;
    this.#cancelled = true;

    if (hasReason) {
      this.#cancelError = reason;
    } else if (this.#sourceError !== kNoShareError) {
      // The source has failed, and is done: a cancel() without a reason (or
      // a dispose) does not turn its error into a clean end.
      this.#keepError = true;
      this.#cleanupFactorySignal();
      return;
    }

    // The consumers waiting for the read report the cancellation once
    // they have been detached, below.
    const callbacks = this.#pullCallbacks;
    this.#pullCallbacks = null;
    if (this.#resolvePull !== null) this.#finishPull();

    try {
      const returnMethod = this.#sourceIterator?.return;
      if (typeof returnMethod === 'function') {
        const cleanup = PromisePrototypeThen(
          PromiseResolve(FunctionPrototypeCall(
            returnMethod, this.#sourceIterator)),
          undefined,
          undefined);
        markPromiseAsHandled(cleanup);
      }
    } catch {
      // Cancellation has precedence over source cleanup errors.
    }

    for (const consumer of this.#consumers) {
      consumer.error = this.#cancelError;
      if (consumer.resolve) {
        if (hasReason) {
          consumer.reject?.(reason);
        } else {
          consumer.resolve(new IterResult(true, undefined));
        }
        consumer.resolve = null;
        consumer.reject = null;
      }
      consumer.detached = true;
      // Its transforms are not flushed, and with a reason they are torn
      // down as by a signal abort: see kSetConsumerStop.
      const stop = consumer.stop;
      consumer.stop = null;
      stop?.(reason);
    }
    this.#consumers.clear();
    this.#buffer.clear();
    this.#bufferedBytes = 0;
    this.#cleanupFactorySignal();

    for (let i = 0; i < this.#pullWaiters.length; i++) {
      this.#pullWaiters[i]();
    }
    this.#pullWaiters = [];
    if (callbacks !== null) {
      for (let i = 0; i < callbacks.length; i++) callbacks[i]();
    }
  }

  [SymbolDispose]() {
    this.cancel();
  }

  // Internal methods

  // Read the consumer's next batch if it is buffered, or the end: returns
  // its result, or kPull if the source must be read first.
  #tryRead(state) {
    if (state.detached) {
      if (state.error !== kNoShareError) throw state.error;
      return new IterResult(true, undefined);
    }

    if (this.#cancelled && !this.#keepError) {
      state.detached = true;
      state.error = this.#cancelError;
      this.#deleteConsumer(state);
      if (state.error !== kNoShareError) throw state.error;
      return new IterResult(true, undefined);
    }

    // Check if data is available in buffer
    const bufferIndex = state.cursor - this.#bufferStart;
    if (bufferIndex < this.#buffer.length) {
      const chunk = this.#readEntry(this.#buffer.get(bufferIndex));
      const cursor = state.cursor;
      state.cursor++;
      if (cursor === this.#cachedMinCursor &&
          --this.#cachedMinCursorConsumers === 0) {
        this.#tryTrimBuffer();
      }
      return new IterResult(false, chunk);
    }

    if (this.#sourceExhausted) {
      state.detached = true;
      this.#deleteConsumer(state);
      if (this.#sourceError !== kNoShareError) {
        state.error = this.#sourceError;
        throw state.error;
      }
      return new IterResult(true, undefined);
    }
    return kPull;
  }

  // A next() that waits for the source, or for an earlier next() that does,
  // gets a promise of its own, settled with the result of `read`, so that
  // return() can settle it at once (see #endReads()). The reads settle in
  // order, as each waits for the previous one.
  #trackRead(state, read) {
    const promise = this.#addRequest(state);
    PromisePrototypeThen(read, state.onReadResult, state.onReadError);
    return promise;
  }

  // Add a pending next() to those of the consumer `state`, and return its
  // promise. The first pending call is kept in `state` itself, and those
  // queued behind it in `state.requests`.
  #addRequest(state) {
    const promise = newPendingPromise();
    const resolve = takeResolve();
    const reject = takeReject();
    if (state.headResolve === null) {
      // The handlers are created by a method of their own, so that no
      // context is allocated for them on every call (see afterPull).
      if (state.onReadResult === undefined) this.#createReadHandlers(state);
      state.headResolve = resolve;
      state.headReject = reject;
    } else {
      state.requests ??= new RingBuffer(1);
      state.requests.push(new PendingRequest(resolve, reject));
    }
    // The promise is returned to the caller, so it is not marked as handled:
    // a rejection nobody handles is reported. The later reads and throw()
    // that wait for it handle both of its outcomes.
    state.pendingNext = promise;
    return promise;
  }

  // The handlers settling the first pending next() of the consumer `state`
  // with the result of its read: the next one, if any, becomes the first.
  #createReadHandlers(state) {
    const shift = () => {
      const requests = state.requests;
      if (requests !== null && requests.length > 0) {
        const next = requests.shift();
        state.headResolve = next.resolve;
        state.headReject = next.reject;
      } else {
        state.headResolve = null;
        state.headReject = null;
        state.pendingNext = null;
      }
    };
    state.onReadResult = (result) => {
      const resolve = state.headResolve;
      // Settled by return() already.
      if (resolve === null) return;
      shift();
      resolve(result);
    };
    state.onReadError = (error) => {
      const reject = state.headReject;
      if (reject === null) return;
      shift();
      reject(error);
    };
  }

  // Resolve the pending next() calls of a consumer that has stopped with the
  // end: the results of their reads are discarded.
  #endReads(state) {
    state.pendingNext = null;
    const resolve = state.headResolve;
    if (resolve === null) return;
    state.headResolve = null;
    state.headReject = null;
    resolve(new IterResult(true, undefined));
    const requests = state.requests;
    if (requests === null) return;
    while (requests.length > 0) {
      requests.shift().resolve(new IterResult(true, undefined));
    }
  }

  // A next() of the consumer `state`, with none pending, that waits for the
  // source: its promise is settled once the source has been read, without
  // a promise of its own for the read in the common case (see afterPull).
  #waitForRead(state) {
    const promise = this.#addRequest(state);
    if (this.#bufferedBytes < this.#options.budget &&
        !this.#sourceExhausted && !this.#cancelled) {
      // afterPull() is created by a method of its own: if it were created
      // here, V8 would allocate the context it captures on every call, even
      // when it already exists. It is called when the read completes, which
      // is at once if reading the source throws.
      state.afterPull ??= this.#createAfterPull(state);
      ArrayPrototypePush(this.#pullCallbacks ??= [], state.afterPull);
      this.#pullFromSource(false);
    } else {
      PromisePrototypeThen(this.#readAsyncLoop(state), state.onReadResult,
                           state.onReadError);
    }
    return promise;
  }

  // Once the source has been read, with room in the buffer: settle the
  // pending next() with the consumer's batch, or read the source again.
  #createAfterPull(state) {
    return () => {
      let result;
      try {
        result = this.#tryRead(state);
      } catch (error) {
        state.onReadError(error);
        return;
      }
      if (result === kPull) {
        PromisePrototypeThen(this.#readAsyncLoop(state), state.onReadResult,
                             state.onReadError);
        return;
      }
      state.onReadResult(result);
    };
  }

  // Read the consumer's next batch once the source has been read. Loops
  // until it gets data, the source is exhausted, or the consumer is
  // detached: multiple consumers may be woken after a single pull, and
  // those that find no data at their cursor must pull again rather than
  // terminate prematurely.
  async #readAsyncLoop(state) {
    for (;;) {
      // Need to pull from source - check buffer limit
      let shouldBuffer;
      if (this.#bufferedBytes < this.#options.budget) {
        shouldBuffer = true;
      } else {
        try {
          shouldBuffer = await this.#waitForBufferSpace();
        } catch (error) {
          state.detached = true;
          if (this.#deleteConsumer(state)) {
            this.#tryTrimBuffer();
          }
          throw error;
        }
      }
      if (shouldBuffer === null) {
        state.detached = true;
        state.error = this.#cancelError;
        this.#deleteConsumer(state);
        if (state.error !== kNoShareError) throw state.error;
        return new IterResult(true, undefined);
      }

      await this.#pullFromSource(!shouldBuffer);
      if (!shouldBuffer) {
        await this.#waitForBufferSpaceAfterDrop();
      }

      const result = this.#tryRead(state);
      if (result !== kPull) return result;
    }
  }

  // Read a batch of the source synchronously, if it can be read so (a sync
  // source normalized by from()) and no read of it is pending. Returns
  // whether the source was read: a batch buffered, or its end or error
  // recorded.
  #pullSync() {
    if (this.#pulling || this.#sourceExhausted || this.#cancelled) {
      return false;
    }
    try {
      const iterator = this.#getSourceIterator();
      const nextSyncBatch = iterator[kNextSyncBatch];
      if (nextSyncBatch === undefined) return false;
      const batch = FunctionPrototypeCall(nextSyncBatch, iterator);
      if (batch === undefined) return false;
      if (batch === null) {
        this.#sourceExhausted = true;
      } else {
        this.#bufferBatch(batch);
      }
    } catch (error) {
      this.#sourceError = error;
      this.#sourceExhausted = true;
    }
    if (this.#sourceExhausted && this.#consumers.size === 0) {
      this.#cleanupFactorySignal();
    }
    for (let i = 0; i < this.#pullWaiters.length; i++) {
      this.#pullWaiters[i]();
    }
    this.#pullWaiters = [];
    return true;
  }

  async #waitForBufferSpace() {
    while (this.#bufferedBytes >= this.#options.budget) {
      if (this.#cancelled ||
          this.#sourceError !== kNoShareError ||
          this.#sourceExhausted) {
        return this.#cancelled ? null : true;
      }

      switch (this.#options.backpressure) {
        case 'strict':
          throw new ERR_OUT_OF_RANGE(
            'buffered bytes', `< ${this.#options.budget}`,
            this.#bufferedBytes);
        case 'unbounded': {
          const promise = newResolveOnlyPromise();
          const resolve = takeResolve();
          ArrayPrototypePush(this.#pullWaiters, resolve);
          await promise;
          break;
        }
        case 'drop-oldest':
          while (this.#bufferedBytes >= this.#options.budget &&
                 this.#buffer.length > 0) {
            const evicted = this.#buffer.shift();
            this.#bufferedBytes -= evicted.byteLength;
            this.#bufferStart++;
          }
          for (const consumer of this.#consumers) {
            if (consumer.cursor < this.#bufferStart) {
              this.#deleteConsumerFromMin(consumer);
              consumer.cursor = this.#bufferStart;
            }
          }
          this.#recomputeMinCursor();
          return true;
        case 'drop-newest':
          return false;
      }
    }
    return true;
  }

  async #waitForBufferSpaceAfterDrop() {
    while (this.#bufferedBytes >= this.#options.budget &&
           !this.#cancelled &&
           this.#sourceError === kNoShareError &&
           !this.#sourceExhausted) {
      const promise = newResolveOnlyPromise();
      const resolve = takeResolve();
      ArrayPrototypePush(this.#pullWaiters, resolve);
      await promise;
    }
  }

  #pullFromSource(discard = false) {
    if (this.#sourceExhausted || this.#cancelled) {
      return PromiseResolve();
    }

    if (this.#pulling) return this.#pullDone;

    this.#pulling = true;
    const promise = newResolveOnlyPromise();
    const resolve = takeResolve();
    this.#pullDone = promise;
    this.#resolvePull = resolve;
    this.#pullDiscard = discard;

    let next;
    try {
      next = this.#getSourceIterator().next();
    } catch (error) {
      this.#onReadError(error);
      return promise;
    }
    PromisePrototypeThen(PromiseResolve(next), this.#onReadResult,
                         this.#onReadError);
    return promise;
  }

  #getSourceIterator() {
    if (!this.#sourceIterator) {
      if (isAsyncIterable(this.#source)) {
        this.#sourceIterator =
          this.#source[SymbolAsyncIterator]();
      } else if (isSyncIterable(this.#source)) {
        const syncIterator =
          this.#source[SymbolIterator]();
        this.#sourceIterator = ObjectSetPrototypeOf({
          // Its result is passed to PromiseResolve().
          next() {
            return syncIterator.next();
          },
          async return() {
            return syncIterator.return?.() ??
                   new IterResult(true, undefined);
          },
        }, null);
      } else {
        throw new ERR_INVALID_ARG_TYPE(
          'source', ['AsyncIterable', 'Iterable'], this.#source);
      }
    }
    return this.#sourceIterator;
  }

  // The handlers of a read of the source, created once per share. A read
  // ended by a cancellation is ignored.
  #onReadResult = (result) => {
    if (this.#resolvePull === null || this.#cancelled) return;
    try {
      if (result.done) {
        this.#sourceExhausted = true;
      } else if (!this.#pullDiscard) {
        this.#bufferBatch(result.value);
      }
    } catch (error) {
      this.#sourceError = error;
      this.#sourceExhausted = true;
    }
    this.#finishPull();
  };

  #onReadError = (error) => {
    if (this.#resolvePull === null || this.#cancelled) return;
    this.#sourceError = error;
    this.#sourceExhausted = true;
    this.#finishPull();
  };

  #finishPull() {
    const resolve = this.#resolvePull;
    this.#resolvePull = null;
    this.#pullDone = null;
    if (this.#sourceExhausted && this.#consumers.size === 0) {
      this.#cleanupFactorySignal();
    }
    this.#pulling = false;
    for (let i = 0; i < this.#pullWaiters.length; i++) {
      this.#pullWaiters[i]();
    }
    this.#pullWaiters = [];
    resolve();
    const callbacks = this.#pullCallbacks;
    if (callbacks !== null) {
      this.#pullCallbacks = null;
      for (let i = 0; i < callbacks.length; i++) callbacks[i]();
    }
  }

  #bufferBatch(batch) {
    const entry = createEntry(batch);
    // 'drop-oldest' evicts whole entries. A single pulled batch can be much
    // larger than the budget (for example when from() combines many values
    // of a sync source), and evicting it would discard every chunk in it,
    // including ones that no consumer has read. Split such batches so that
    // eviction keeps the newest chunks that fit the budget.
    const entries = this.#options.backpressure === 'drop-oldest' ?
      splitBatchEntry(entry, this.#options.budget) : undefined;
    if (entries === undefined) {
      this.#buffer.push(entry);
    } else {
      for (let i = 0; i < entries.length; i++) {
        this.#buffer.push(entries[i]);
      }
    }
    this.#bufferedBytes += entry.byteLength;
  }

  #tryTrimBuffer() {
    // Retain buffered data for consumers that attach while none are active.
    // Without this, the last consumer detaching would discard entries that
    // a late-joining consumer has not read and cannot get back from the
    // source.
    if (this.#consumers.size === 0) return;
    if (this.#cachedMinCursorConsumers === 0) {
      this.#recomputeMinCursor();
    }
    const trimCount = this.#cachedMinCursor - this.#bufferStart;
    if (trimCount > 0) {
      for (let i = 0; i < trimCount; i++) {
        const evicted = this.#buffer.get(i);
        this.#bufferedBytes -= evicted.byteLength;
      }
      this.#buffer.trimFront(trimCount);
      this.#bufferStart = this.#cachedMinCursor;
      for (let i = 0; i < this.#pullWaiters.length; i++) {
        this.#pullWaiters[i]();
      }
      this.#pullWaiters = [];
    }
  }

  #readEntry(entry) {
    try {
      return validateBatchEntry(entry);
    } catch (error) {
      this.cancel(error);
      this.#buffer.clear();
      this.#bufferedBytes = 0;
      throw error;
    }
  }

  #recomputeMinCursor() {
    const { minCursor, minCursorConsumers } = getMinCursor(
      this.#consumers, this.#bufferStart + this.#buffer.length);
    this.#cachedMinCursor = minCursor;
    this.#cachedMinCursorConsumers = minCursorConsumers;
  }

  #cleanupFactorySignal() {
    if (this.#abortHandler !== undefined) {
      removeAbortAlgorithm(this.#options.signal, this.#abortHandler);
      this.#abortHandler = undefined;
    }
  }

  #deleteConsumerFromMin(consumer) {
    if (consumer.cursor === this.#cachedMinCursor) {
      this.#cachedMinCursorConsumers--;
      return this.#cachedMinCursorConsumers === 0;
    }
    return false;
  }

  #deleteConsumer(consumer) {
    if (this.#consumers.delete(consumer)) {
      const shouldTrimBuffer = this.#deleteConsumerFromMin(consumer);
      if (this.#sourceExhausted && this.#consumers.size === 0) {
        this.#cleanupFactorySignal();
      }
      return shouldTrimBuffer;
    }
    return false;
  }
}

// =============================================================================
// Sync Share Implementation
// =============================================================================

class SyncShareImpl {
  #source;
  #options;
  #buffer = new RingBuffer();
  #bufferStart = 0;
  #consumers = new SafeSet();
  #sourceIterator = null;
  #sourceExhausted = false;
  #sourceError = kNoShareError;
  #cancelled = false;
  #pulling = false;
  #cachedMinCursor = 0;
  #cachedMinCursorConsumers = 0;
  /** Cumulative byte size of buffered entries */
  #bufferedBytes = 0;

  constructor(source, options) {
    this.#source = source;
    this.#options = options;
  }

  get consumerCount() {
    return this.#consumers.size;
  }

  pull(...transforms) {
    // The transforms are validated first, as share.pull() does: also for a
    // cancelled share, and before a consumer is registered.
    snapshotSyncTransforms(transforms);

    // A consumer of a cancelled share is not registered, reads no buffered
    // data and does not call any of the transforms.
    if (this.#cancelled) {
      return this.#createCancelledConsumer();
    }

    const rawConsumer = this.#createRawConsumer();

    if (transforms.length > 0) {
      return pullSyncWithConsumerStop(rawConsumer, transforms);
    }
    return rawConsumer;
  }

  // Its next() throws the reason given to cancel(), or the error the source
  // had failed with before a cancel() without a reason (both are stored as
  // the source error).
  #createCancelledConsumer() {
    const error = this.#sourceError;
    return {
      __proto__: null,
      [SymbolIterator]() {
        return ObjectSetPrototypeOf({
          next() {
            if (error !== kNoShareError) throw error;
            return new IterResult(true, undefined);
          },
          return() {
            return new IterResult(true, undefined);
          },
          throw(error) {
            throw error;
          },
        }, null);
      },
    };
  }

  #createRawConsumer() {
    const state = ObjectSetPrototypeOf({
      cursor: this.#bufferStart,
      detached: false,
      error: kNoShareError,
      // Set by a pipeline of transforms reading the consumer (see
      // kSetConsumerStop).
      stop: null,
    }, null);

    this.#consumers.add(state);
    if (this.#consumers.size === 1) {
      this.#cachedMinCursor = state.cursor;
      this.#cachedMinCursorConsumers = 1;
    } else if (state.cursor === this.#cachedMinCursor) {
      this.#cachedMinCursorConsumers++;
    } else {
      this.#recomputeMinCursor();
    }
    const self = this;

    return {
      __proto__: null,
      [kSetConsumerStop](stop) {
        state.stop = stop;
      },
      [SymbolIterator]() {
        return ObjectSetPrototypeOf({
          next() {
            if (state.detached) {
              if (state.error !== kNoShareError) throw state.error;
              return new IterResult(true, undefined);
            }

            // The data buffered for the consumer is read first, even once
            // the source has failed (also after a cancel() without a reason,
            // which keeps the error), as for the async share.
            const bufferIndex = state.cursor - self.#bufferStart;
            if (bufferIndex < self.#buffer.length) {
              const chunk = self.#readEntry(self.#buffer.get(bufferIndex));
              const cursor = state.cursor;
              state.cursor++;
              if (cursor === self.#cachedMinCursor &&
                  --self.#cachedMinCursorConsumers === 0) {
                self.#tryTrimBuffer();
              }
              return new IterResult(false, chunk);
            }

            if (self.#sourceError !== kNoShareError) {
              state.detached = true;
              state.error = self.#sourceError;
              self.#deleteConsumer(state);
              throw state.error;
            }
            if (self.#cancelled) {
              state.detached = true;
              self.#deleteConsumer(state);
              return new IterResult(true, undefined);
            }

            if (self.#sourceExhausted) {
              state.detached = true;
              self.#deleteConsumer(state);
              return new IterResult(true, undefined);
            }

            // Check buffer limit. 'unbounded' and 'drop-newest' are rejected
            // by shareSync().
            if (self.#bufferedBytes >= self.#options.budget) {
              switch (self.#options.backpressure) {
                case 'strict': {
                  const error = new ERR_OUT_OF_RANGE(
                    'buffered bytes', `< ${self.#options.budget}`,
                    self.#bufferedBytes);
                  // Detach before throwing, as the async share does. Neither
                  // for...of nor a transform pipeline calls return() when
                  // next() throws, so a consumer left registered here would
                  // keep its cursor forever and wedge the other consumers.
                  state.detached = true;
                  if (self.#deleteConsumer(state)) {
                    self.#tryTrimBuffer();
                  }
                  throw error;
                }
                case 'drop-oldest':
                  while (self.#bufferedBytes >= self.#options.budget &&
                         self.#buffer.length > 0) {
                    const evicted = self.#buffer.shift();
                    self.#bufferedBytes -= evicted.byteLength;
                    self.#bufferStart++;
                  }
                  for (const consumer of self.#consumers) {
                    if (consumer.cursor < self.#bufferStart) {
                      self.#deleteConsumerFromMin(consumer);
                      consumer.cursor = self.#bufferStart;
                    }
                  }
                  self.#recomputeMinCursor();
                  break;
              }
            }

            self.#pullFromSource();

            if (self.#sourceError !== kNoShareError) {
              state.detached = true;
              state.error = self.#sourceError;
              self.#deleteConsumer(state);
              throw state.error;
            }

            const newBufferIndex = state.cursor - self.#bufferStart;
            if (newBufferIndex < self.#buffer.length) {
              const chunk = self.#readEntry(self.#buffer.get(newBufferIndex));
              const cursor = state.cursor;
              state.cursor++;
              if (cursor === self.#cachedMinCursor &&
                  --self.#cachedMinCursorConsumers === 0) {
                self.#tryTrimBuffer();
              }
              return new IterResult(false, chunk);
            }

            if (self.#sourceExhausted) {
              state.detached = true;
              self.#deleteConsumer(state);
              return new IterResult(true, undefined);
            }

            return new IterResult(true, undefined);
          },

          return() {
            state.detached = true;
            if (self.#deleteConsumer(state)) {
              self.#tryTrimBuffer();
            }
            return new IterResult(true, undefined);
          },

          // Stops the consumer as return() does, then throws `error`, as the
          // async share's consumers reject with it.
          throw(error) {
            state.detached = true;
            state.error = kNoShareError;
            if (self.#deleteConsumer(state)) {
              self.#tryTrimBuffer();
            }
            throw error;
          },
        }, null);
      },
    };
  }

  cancel(reason) {
    if (this.#cancelled) return;
    const hasReason = reason !== undefined;
    this.#cancelled = true;

    if (hasReason) {
      this.#sourceError = reason;
    } else if (this.#sourceError !== kNoShareError) {
      // The source has failed, and is done: a cancel() without a reason (or
      // a dispose) does not turn its error into a clean end. The consumers
      // still throw it.
      return;
    }

    try {
      const returnMethod = this.#sourceIterator?.return;
      if (typeof returnMethod === 'function') {
        FunctionPrototypeCall(returnMethod, this.#sourceIterator);
      }
    } catch {
      // Cancellation has precedence over source cleanup errors.
    }

    for (const consumer of this.#consumers) {
      if (hasReason) consumer.error = reason;
      consumer.detached = true;
      if (!hasReason) {
        // Its transforms are not flushed: see kSetConsumerStop.
        const stop = consumer.stop;
        consumer.stop = null;
        stop?.();
      }
    }
    this.#consumers.clear();
  }

  [SymbolDispose]() {
    this.cancel();
  }

  #pullFromSource() {
    if (this.#sourceExhausted || this.#cancelled) return;

    // A source that reads from its own share would re-enter its own
    // iterator. Fail that read without touching the share's state; the
    // source sees the error and may handle it.
    if (this.#pulling) {
      throw new ERR_INVALID_STATE(
        'shareSync() source cannot be read while it is producing a value');
    }

    this.#pulling = true;
    try {
      this.#sourceIterator ||= this.#source[SymbolIterator]();

      const result = this.#sourceIterator.next();

      if (result.done) {
        this.#sourceExhausted = true;
      } else {
        this.#bufferBatch(result.value);
      }
    } catch (error) {
      this.#sourceError = error;
      this.#sourceExhausted = true;
    } finally {
      this.#pulling = false;
    }
  }

  #bufferBatch(batch) {
    const entry = createEntry(batch);
    // 'drop-oldest' evicts whole entries. A single pulled batch can be much
    // larger than the budget (for example when from() combines many values
    // of a sync source), and evicting it would discard every chunk in it,
    // including ones that no consumer has read. Split such batches so that
    // eviction keeps the newest chunks that fit the budget.
    const entries = this.#options.backpressure === 'drop-oldest' ?
      splitBatchEntry(entry, this.#options.budget) : undefined;
    if (entries === undefined) {
      this.#buffer.push(entry);
    } else {
      for (let i = 0; i < entries.length; i++) {
        this.#buffer.push(entries[i]);
      }
    }
    this.#bufferedBytes += entry.byteLength;
  }

  #tryTrimBuffer() {
    // Retain buffered data for consumers that attach while none are active.
    // Without this, the last consumer detaching would discard entries that
    // a late-joining consumer has not read and cannot get back from the
    // source.
    if (this.#consumers.size === 0) return;
    if (this.#cachedMinCursorConsumers === 0) {
      this.#recomputeMinCursor();
    }
    const trimCount = this.#cachedMinCursor - this.#bufferStart;
    if (trimCount > 0) {
      for (let i = 0; i < trimCount; i++) {
        const evicted = this.#buffer.get(i);
        this.#bufferedBytes -= evicted.byteLength;
      }
      this.#buffer.trimFront(trimCount);
      this.#bufferStart = this.#cachedMinCursor;
    }
  }

  #readEntry(entry) {
    try {
      return validateBatchEntry(entry);
    } catch (error) {
      this.cancel(error);
      this.#buffer.clear();
      this.#bufferedBytes = 0;
      throw error;
    }
  }

  #recomputeMinCursor() {
    const { minCursor, minCursorConsumers } = getMinCursor(
      this.#consumers, this.#bufferStart + this.#buffer.length);
    this.#cachedMinCursor = minCursor;
    this.#cachedMinCursorConsumers = minCursorConsumers;
  }

  #deleteConsumerFromMin(consumer) {
    if (consumer.cursor === this.#cachedMinCursor) {
      this.#cachedMinCursorConsumers--;
      return this.#cachedMinCursorConsumers === 0;
    }
    return false;
  }

  #deleteConsumer(consumer) {
    if (this.#consumers.delete(consumer)) {
      return this.#deleteConsumerFromMin(consumer);
    }
    return false;
  }
}

// =============================================================================
// Public API
// =============================================================================

function callShareProtocol(protocol, input, options, name) {
  const result = FunctionPrototypeCall(protocol, input, options);
  if (result === null || typeof result !== 'object') {
    throw new ERR_INVALID_RETURN_VALUE(
      'an object', `[Symbol.for('Stream.${name}')]`, result);
  }
  return result;
}

function share(source, options) {
  // A source implementing the share protocol creates the share itself, and
  // is passed the options as given.
  const protocol = getProtocolMethod(source, shareProtocol);
  if (protocol !== undefined) {
    return callShareProtocol(protocol, source, options, 'shareProtocol');
  }
  options = converters.ShareOptions(options, {
    __proto__: null,
    context: 'options',
  });
  const {
    budget = kMultiConsumerDefaultBudget,
    backpressure = 'strict',
    signal,
  } = options;
  validateBudget(budget);

  const opts = {
    __proto__: null,
    budget,
    backpressure,
    signal,
  };

  // Already aborted: the share is cancelled with the abort reason, and the
  // source is not normalized.
  if (isAborted(signal)) {
    const cancelled = new ShareImpl(undefined, opts);
    cancelled.cancel(getAbortReason(signal));
    return cancelled;
  }

  // Normalize source via from() - accepts strings, ArrayBuffers, protocols, etc.
  const normalized = from(source);
  const shareImpl = new ShareImpl(normalized, opts);

  if (signal) {
    shareImpl[kSetFactorySignal](signal);
  }

  return shareImpl;
}

function shareSync(source, options) {
  // A source implementing the sync share protocol creates the share itself,
  // and is passed the options as given.
  const protocol = getProtocolMethod(source, shareSyncProtocol);
  if (protocol !== undefined) {
    return callShareProtocol(protocol, source, options, 'shareSyncProtocol');
  }
  options = converters.ShareSyncOptions(options, {
    __proto__: null,
    context: 'options',
  });
  const {
    budget = kMultiConsumerDefaultBudget,
    backpressure = 'strict',
  } = options;
  validateBudget(budget);
  // A synchronous consumer can neither wait for the slowest consumer to
  // release budget ('unbounded') nor keep pulling and discarding until it
  // does ('drop-newest'): the slowest consumer cannot advance while the
  // call is running.
  if (backpressure === 'unbounded' || backpressure === 'drop-newest') {
    throw new ERR_INVALID_ARG_VALUE(
      'options.backpressure', backpressure,
      `${backpressure} is not supported by shareSync()`);
  }

  const opts = {
    __proto__: null,
    budget,
    backpressure,
  };

  // Normalize source via fromSync() - accepts strings, ArrayBuffers, protocols, etc.
  // As for share(), the options are converted first.
  const normalized = fromSync(source);
  return new SyncShareImpl(normalized, opts);
}

const Share = {
  __proto__: null,
  from(input, options) {
    const protocol = getProtocolMethod(input, shareProtocol);
    if (protocol !== undefined) {
      return callShareProtocol(protocol, input, options, 'shareProtocol');
    }
    if (isAsyncIterable(input) || isSyncIterable(input)) {
      return share(input, options);
    }
    throw new ERR_INVALID_ARG_TYPE(
      'input', ['Shareable', 'AsyncIterable', 'Iterable'], input);
  },
};

const SyncShare = {
  __proto__: null,
  fromSync(input, options) {
    const protocol = getProtocolMethod(input, shareSyncProtocol);
    if (protocol !== undefined) {
      return callShareProtocol(protocol, input, options, 'shareSyncProtocol');
    }
    if (isSyncIterable(input)) {
      return shareSync(input, options);
    }
    throw new ERR_INVALID_ARG_TYPE(
      'input', ['SyncShareable', 'Iterable'], input);
  },
};

module.exports = {
  Share,
  SyncShare,
  share,
  shareSync,
};
