'use strict';

// New Streams API - Broadcast
//
// Push-model multi-consumer streaming. A single writer can push data to
// multiple consumers. Each consumer has an independent cursor into a
// shared buffer.

const {
  ArrayIsArray,
  ArrayPrototypePush,
  FunctionPrototypeCall,
  ObjectSetPrototypeOf,
  PromisePrototypeThen,
  PromiseReject,
  PromiseResolve,
  PromiseWithResolvers,
  SafePromisePrototypeFinally,
  SafePromiseRace,
  SafeSet,
  Symbol,
  SymbolAsyncDispose,
  SymbolAsyncIterator,
  SymbolDispose,
} = primordials;

const {
  addAbortAlgorithm,
  getAbortReason,
  isAborted,
  lazyDOMException,
  removeAbortAlgorithm,
  throwIfAborted,
} = require('internal/util');
const {
  AbortController,
  abortSignal,
  getControllerSignal,
} = require('internal/abort_controller');

const { markPromiseAsHandled } = internalBinding('util');

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_RETURN_VALUE,
    ERR_INVALID_STATE,
  },
} = require('internal/errors');

const {
  broadcastProtocol,
  drainableProtocol,
} = require('internal/streams/iter/types');

const {
  from,
  isAsyncIterable,
  isSyncIterable,
  kNextSyncBatch,
} = require('internal/streams/iter/from');

const {
  kSetConsumerStop,
  pullWithConsumerCleanup,
} = require('internal/streams/iter/pull');

const {
  IterResult,
  PendingRequest,
  PendingWrite,
  QueuedThrow,
  kMultiConsumerDefaultBudget,
  kResolvedPromise,
  convertChunks,
  createAbortedIterable,
  createEntry,
  snapshotByteView,
  getProtocolMethod,
  getWriterSignal,
  getMinCursor,
  onSignalAbort,
  parsePullArgs,
  toWriterUint8Array,
  raceSignal,
  validateBatchEntry,
  validateBudget,
  newPendingPromise,
  takeReject,
  takeResolve,
} = require('internal/streams/iter/utils');
const {
  converters,
} = require('internal/streams/iter/webidl');

const {
  RingBuffer,
} = require('internal/streams/iter/ringbuffer');

const kCancelWriter = Symbol('kCancelWriter');
const kWrite = Symbol('kWrite');
const kEnd = Symbol('kEnd');
const kAbort = Symbol('kAbort');
const kCanWrite = Symbol('kCanWrite');
const kOnBufferDrained = Symbol('kOnBufferDrained');
const kOnEndDrained = Symbol('kOnEndDrained');
const kOnCancel = Symbol('kOnCancel');
const kPendingWriteRemoved = Symbol('kPendingWriteRemoved');
const kNoBroadcastError = Symbol('kNoBroadcastError');
const kSetFactorySignal = Symbol('kSetFactorySignal');
// Write a batch of from() (already a Uint8Array[]), without converting it:
// synchronously, returning whether it was written, or asynchronously.
const kWriteBatchSync = Symbol('kWriteBatchSync');
const kWriteBatch = Symbol('kWriteBatch');

function raceEndWithSignal(promise, signal) {
  if (!signal) return promise;

  const { promise: aborted, reject } = PromiseWithResolvers();
  const onAbort = () => reject(getAbortReason(signal));
  addAbortAlgorithm(signal, onAbort);
  if (isAborted(signal)) onAbort();

  return SafePromisePrototypeFinally(
    SafePromiseRace([promise, aborted]),
    () => removeAbortAlgorithm(signal, onAbort),
  );
}

// =============================================================================
// Broadcast Implementation
// =============================================================================

class BroadcastImpl {
  #buffer = new RingBuffer();
  #bufferStart = 0;
  #consumers = new SafeSet();
  // Consumers with a pending resolve, each at most once. A RingBuffer
  // rather than a Set: adding, clearing and iterating a Set allocate, and
  // this changes for every chunk that consumers wait for.
  #waiters = new RingBuffer(4);
  // The list #notifyConsumers() swaps in for #waiters (see there).
  #spareWaiters = new RingBuffer(4);
  #ended = false;
  #error;
  #errored = false;
  #cancelled = false;
  #options;
  #writer = null;
  #cachedMinCursor = 0;
  #cachedMinCursorConsumers = 0;
  #abortHandler;
  /** Cumulative byte size of buffered entries */
  #bufferedBytes = 0;

  constructor(options) {
    this.#options = options;
    this[kOnBufferDrained] = null;
    this[kOnEndDrained] = null;
    this[kOnCancel] = null;
  }

  setWriter(writer) {
    this.#writer = writer;
  }

  [kSetFactorySignal](signal) {
    // Aborting the signal errors the writer, then cancels the broadcast,
    // both with the abort reason: the writer is not reported as closed.
    this.#abortHandler = () => {
      const reason = getAbortReason(signal);
      this.#writer?.fail(reason);
      this.cancel(reason);
    };
    onSignalAbort(signal, this.#abortHandler);
  }

  get backpressurePolicy() {
    return this.#options.backpressure;
  }

  get consumerCount() {
    return this.#consumers.size;
  }

  push(...args) {
    const parsed = parsePullArgs(args);
    const { transforms } = parsed;
    const options = converters.PullOptions(parsed.options, {
      __proto__: null,
      context: 'options',
    });
    const { signal } = options;

    // A consumer of a cancelled broadcast is not registered, reads no
    // buffered data and does not call any of the transforms.
    if (this.#cancelled) {
      return this.#createCancelledConsumer();
    }

    // Avoid registering a consumer that the pre-aborted pipeline will never
    // read or detach.
    if (isAborted(signal)) return createAbortedIterable(getAbortReason(signal));

    const rawConsumer = this.#createRawConsumer();

    // When transforms are present, delegate to pull() which creates its
    // own internal AbortController that follows the external signal.
    // When no transforms, return rawConsumer directly (controller elided
    // per PULL-02 optimization -- no transforms means no signal recipient).
    if (transforms.length > 0 || signal) {
      return pullWithConsumerCleanup(rawConsumer, transforms, signal);
    }
    return rawConsumer;
  }

  // Its pulls reject with the reason given to cancel(), or the error the
  // writer had failed with before a cancel() without a reason.
  #createCancelledConsumer() {
    const hasReason = this.#errored;
    const reason = this.#error;
    const kDone = PromiseResolve(new IterResult(true, undefined));
    return {
      __proto__: null,
      [SymbolAsyncIterator]() {
        return ObjectSetPrototypeOf({
          next() {
            return hasReason ? PromiseReject(reason) : kDone;
          },
          return() {
            return kDone;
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
      // Start at the oldest buffered entry so late-joining consumers
      // can read data already in the buffer.
      cursor: this.#bufferStart,
      resolve: null,
      reject: null,
      // Reads requested while another one is pending. Rarely used, so it
      // starts small.
      pending: new RingBuffer(1),
      detached: false,
      error: kNoBroadcastError,
      // Set by a pipeline of transforms reading the consumer (see
      // kSetConsumerStop).
      stop: null,
      // The promise of the last next() call that had to wait, and the
      // throw() waiting for it, if any (see QueuedThrow).
      lastNext: null,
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

    const kDone = PromiseResolve(
      new IterResult(true, undefined));

    function detach() {
      state.detached = true;
      self.#deleteWaiter(state);
      if (state.resolve) {
        state.resolve(new IterResult(true, undefined));
      }
      self.#resolvePendingDone(state);
      if (self.#deleteConsumer(state)) {
        self.#tryTrimBuffer();
      }
      self.#notifyEndDrained();
    }

    // throw() once no read is pending: stop as return() does.
    function stopForThrow(error) {
      detach();
      state.error = kNoBroadcastError;
      return PromiseReject(error);
    }

    return {
      __proto__: null,
      [kSetConsumerStop](stop) {
        state.stop = stop;
      },
      [SymbolAsyncIterator]() {
        return ObjectSetPrototypeOf({
          next() {
            if (state.queuedThrow?.waiting) return state.queuedThrow.next();
            if (state.detached) {
              if (state.error !== kNoBroadcastError) {
                return PromiseReject(state.error);
              }
              return kDone;
            }

            const bufferIndex = state.cursor - self.#bufferStart;
            if (bufferIndex < self.#buffer.length) {
              const chunk = self.#readEntry(self.#buffer.get(bufferIndex));
              if (chunk === null) return PromiseReject(self.#error);
              const cursor = state.cursor;
              state.cursor++;
              if (cursor === self.#cachedMinCursor &&
                  --self.#cachedMinCursorConsumers === 0) {
                self.#tryTrimBuffer();
              }
              return PromiseResolve(
                new IterResult(false, chunk));
            }

            if (self.#errored) {
              state.detached = true;
              state.error = self.#error;
              if (self.#deleteConsumer(state)) self.#tryTrimBuffer();
              self.#notifyEndDrained();
              return PromiseReject(self.#error);
            }

            if (self.#ended || self.#cancelled) {
              detach();
              return kDone;
            }

            if (state.resolve) {
              const promise = newPendingPromise();
              const resolve = takeResolve();
              const reject = takeReject();
              state.pending.push(new PendingRequest(resolve, reject));
              state.lastNext = promise;
              return promise;
            }

            const promise = newPendingPromise();
            const resolve = takeResolve();
            const reject = takeReject();
            state.resolve = resolve;
            state.reject = reject;
            state.lastNext = promise;
            self.#waiters.push(state);
            return promise;
          },

          // Later reads report the end, even if the writer had failed.
          return() {
            detach();
            state.error = kNoBroadcastError;
            state.queuedThrow?.abandon();
            return kDone;
          },

          // Once the pending next() calls have settled, stops the consumer
          // as return() does, then rejects with `error`.
          throw(error) {
            if (state.queuedThrow?.waiting || state.resolve !== null ||
                state.pending.length > 0) {
              state.queuedThrow ??= new QueuedThrow(stopForThrow);
              return state.queuedThrow.throw(error, state.lastNext);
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
    if (!hasReason && this.#errored) {
      // The writer has failed: a cancel() without a reason (or a dispose)
      // does not turn its error into a clean end. The consumers still read
      // the data buffered for them and then reject with the error, as do
      // consumers created later.
      this.#cancelled = true;
      this.#cleanupFactorySignal();
      const onCancel = this[kOnCancel];
      this[kOnCancel] = null;
      onCancel?.(reason);
      return;
    }
    this.#cancelled = true;
    this.#ended = true; // Prevents [kAbort]() from redundantly iterating consumers

    if (hasReason) {
      this.#error = reason;
      this.#errored = true;
    }

    for (const consumer of this.#consumers) {
      if (consumer.resolve) {
        if (hasReason) {
          consumer.reject?.(reason);
        } else {
          consumer.resolve(new IterResult(true, undefined));
        }
        consumer.resolve = null;
        consumer.reject = null;
      }
      if (hasReason) {
        consumer.error = reason;
        this.#rejectPending(consumer, reason);
      } else {
        this.#resolvePendingDone(consumer);
      }
      // Its transforms are not flushed, and with a reason they are torn
      // down as by a signal abort: see kSetConsumerStop.
      const stop = consumer.stop;
      consumer.stop = null;
      stop?.(reason);
      consumer.detached = true;
    }
    this.#consumers.clear();
    this.#waiters.clear();
    this.#cachedMinCursorConsumers = 0;
    // Discard the buffered data: no consumer can read it anymore. Data still
    // buffered has not been delivered to every consumer.
    const discarded = this.#buffer.length > 0;
    this.#bufferStart += this.#buffer.length;
    this.#buffer.clear();
    this.#bufferedBytes = 0;
    // Then reject the pending writes, so that the pump doesn't hang. The
    // buffer has no room for them anymore: they are not written.
    this.#writer?.[kCancelWriter](reason, discarded);
    this.#cleanupFactorySignal();
    const onCancel = this[kOnCancel];
    this[kOnCancel] = null;
    onCancel?.(reason);
  }

  [SymbolDispose]() {
    this.cancel();
  }

  // Methods accessed by BroadcastWriter via symbol keys

  [kWrite](entry) {
    if (this.#ended || this.#cancelled) return false;

    const batchSize = entry.byteLength;
    let droppedOldest = false;

    // Skip empty chunks -- zero-byte writes would accumulate infinitely
    // without ever triggering backpressure under a byte-budget model.
    if (batchSize === 0) return true;

    if (this.#bufferedBytes >= this.#options.budget) {
      switch (this.#options.backpressure) {
        case 'strict':
        case 'unbounded':
          return false;
        case 'drop-oldest':
          droppedOldest = true;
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
          break;
        case 'drop-newest':
          return true;
      }
    }

    this.#buffer.push(entry);
    this.#bufferedBytes += batchSize;
    this.#notifyConsumers();
    if (droppedOldest &&
        this.#bufferedBytes < this.#options.budget) {
      this[kOnBufferDrained]?.();
    }
    return true;
  }

  [kEnd]() {
    if (this.#ended) return;
    this.#ended = true;

    for (const consumer of this.#consumers) {
      while (consumer.resolve) {
        const bufferIndex = consumer.cursor - this.#bufferStart;
        if (bufferIndex < this.#buffer.length) {
          const chunk = this.#readEntry(this.#buffer.get(bufferIndex));
          if (chunk === null) return;
          const cursor = consumer.cursor;
          consumer.cursor++;
          if (cursor === this.#cachedMinCursor &&
              --this.#cachedMinCursorConsumers === 0) {
            this.#tryTrimBuffer();
          }
          consumer.resolve(new IterResult(false, chunk));
        } else {
          consumer.resolve(new IterResult(true, undefined));
          this.#resolvePendingDone(consumer);
          consumer.detached = true;
        }
        consumer.resolve = null;
        consumer.reject = null;
        if (consumer.detached && this.#deleteConsumer(consumer)) {
          this.#tryTrimBuffer();
          break;
        }
      }
    }
    this.#waiters.clear();
    this.#notifyEndDrained();
  }

  [kAbort](reason) {
    if (this.#errored) return;
    this.#errored = true;
    this.#error = reason;
    this.#ended = true;

    // A consumer reads the entries still buffered for it, then rejects with
    // the reason (see next()), as a consumer added later does. A consumer
    // waiting for data has none left: its pending reads reject now, and it
    // is detached.
    for (const consumer of this.#consumers) {
      if (consumer.reject) {
        consumer.reject(reason);
        consumer.resolve = null;
        consumer.reject = null;
        this.#rejectPending(consumer, reason);
        consumer.error = reason;
        consumer.detached = true;
        if (this.#deleteConsumer(consumer)) this.#tryTrimBuffer();
      }
    }
    this.#waiters.clear();
    this.#notifyEndDrained();
  }

  // Detach every consumer with `reason`, discarding what they have not read.
  #rejectConsumers(reason) {
    for (const consumer of this.#consumers) {
      if (consumer.reject) {
        consumer.reject(reason);
        consumer.resolve = null;
        consumer.reject = null;
      }
      this.#rejectPending(consumer, reason);
      consumer.error = reason;
      consumer.detached = true;
    }
    this.#consumers.clear();
    this.#waiters.clear();
    this.#cachedMinCursorConsumers = 0;
    this.#cleanupFactorySignal();
  }

  /**
   * Check whether the slots buffer has capacity.
   * Returns null if ended/cancelled, true/false otherwise.
   * @returns {boolean | null}
   */
  [kCanWrite]() {
    if (this.#ended || this.#cancelled) return null;
    if (this.#bufferedBytes >= this.#options.budget) {
      return false;
    }
    return true;
  }

  // Private methods

  #notifyEndDrained() {
    // A cancel() settles the writer itself (see kCancelWriter): stopping a
    // consumer's transforms during the cancel detaches the consumer, which
    // must not close the writer as if its data had all been delivered.
    if (this.#cancelled) return;
    if (this.#ended && this.#consumers.size === 0) {
      this.#cleanupFactorySignal();
      this[kOnEndDrained]?.();
    }
  }

  #cleanupFactorySignal() {
    if (this.#abortHandler !== undefined) {
      removeAbortAlgorithm(this.#options.signal, this.#abortHandler);
      this.#abortHandler = undefined;
    }
  }

  #recomputeMinCursor() {
    const { minCursor, minCursorConsumers } = getMinCursor(
      this.#consumers, this.#bufferStart + this.#buffer.length);
    this.#cachedMinCursor = minCursor;
    this.#cachedMinCursorConsumers = minCursorConsumers;
  }

  #tryTrimBuffer() {
    // Retain buffered data for consumers that attach while none are active.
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

      if (this[kOnBufferDrained] &&
          this.#bufferedBytes < this.#options.budget) {
        this[kOnBufferDrained]();
      }
    }
  }

  #readEntry(entry) {
    try {
      return validateBatchEntry(entry);
    } catch (error) {
      this.#writer.fail(error);
      if (!this.#errored) this[kAbort](error);
      // The buffered data can no longer be read.
      this.#rejectConsumers(error);
      this.#buffer.clear();
      this.#bufferedBytes = 0;
      return null;
    }
  }

  #notifyConsumers() {
    const waiters = this.#waiters;
    if (waiters.length === 0) return;
    // Swap out the waiters list so consumers that re-wait during
    // resolve don't get processed twice in this cycle. This runs for every
    // write that consumers are waiting for, so the two lists are swapped
    // back and forth rather than a new one created each time; a nested
    // call, while the spare list is in use, gets a new one.
    this.#waiters = this.#spareWaiters ?? new RingBuffer(4);
    this.#spareWaiters = null;
    try {
      this.#notifyWaiters(waiters);
    } finally {
      waiters.clear();
      this.#spareWaiters = waiters;
    }
  }

  #deleteWaiter(consumer) {
    const index = this.#waiters.indexOf(consumer);
    if (index !== -1) this.#waiters.removeAt(index);
  }

  #notifyWaiters(waiters) {
    let consumer;
    while ((consumer = waiters.shift()) !== undefined) {
      if (consumer.resolve) {
        const bufferIndex = consumer.cursor - this.#bufferStart;
        if (bufferIndex < this.#buffer.length) {
          const chunk = this.#readEntry(this.#buffer.get(bufferIndex));
          if (chunk === null) return;
          const cursor = consumer.cursor;
          consumer.cursor++;
          if (cursor === this.#cachedMinCursor &&
              --this.#cachedMinCursorConsumers === 0) {
            this.#tryTrimBuffer();
          }
          const resolve = consumer.resolve;
          consumer.resolve = null;
          consumer.reject = null;
          resolve(new IterResult(false, chunk));
          if (consumer.detached && this.#deleteConsumer(consumer)) {
            this.#tryTrimBuffer();
          } else if (this.#promotePending(consumer)) {
            this.#waiters.push(consumer);
          }
        } else {
          // Still waiting -- put back
          this.#waiters.push(consumer);
        }
      }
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
      return this.#deleteConsumerFromMin(consumer);
    }
    return false;
  }

  #promotePending(consumer) {
    const next = consumer.pending.shift();
    if (next === undefined) return false;
    consumer.resolve = next.resolve;
    consumer.reject = next.reject;
    return true;
  }

  #resolvePendingDone(consumer) {
    if (consumer.resolve) {
      consumer.resolve = null;
      consumer.reject = null;
    }
    while (consumer.pending.length > 0) {
      consumer.pending.shift().resolve(
        new IterResult(true, undefined));
    }
  }

  #rejectPending(consumer, reason) {
    while (consumer.pending.length > 0) {
      consumer.pending.shift().reject(reason);
    }
  }
}

// =============================================================================
// BroadcastWriter
// =============================================================================

let getBroadcastPendingWrites;

class BroadcastWriter {
  #broadcast;
  #totalBytes = 0;
  #state = 'open';
  #error;
  #pendingEnd;
  #pendingWrites = new RingBuffer();
  #pendingDrains = [];
  // AbortController behind writer.signal, created on first access.
  #stopController = null;
  // Whether the writer stopped for a reason other than end().
  #stopped = false;
  #stopReason;

  static {
    // Used in wireBroadcastWriteSignal ensure the signal listener can be
    // constructed without closing over the chunk data, which may be large.
    getBroadcastPendingWrites = (obj) => obj.#pendingWrites;
  }

  constructor(broadcastImpl) {
    this.#broadcast = broadcastImpl;

    this.#broadcast[kOnBufferDrained] = () => {
      this.#resolvePendingWrites();
      if (this.#state === 'open') {
        this.#resolvePendingDrains(true);
      }
    };
    this.#broadcast[kOnEndDrained] = () => this.#endDrained();
  }

  // The drainable protocol works with Stream.ondrain to provide a notification
  // when the writer can accept more data after being backpressured.
  [drainableProtocol]() {
    const canWrite = this.canWrite;
    if (canWrite === null) return null;
    if (canWrite) return PromiseResolve(true);
    const promise = newPendingPromise();
    const resolve = takeResolve();
    const reject = takeReject();
    ArrayPrototypePush(this.#pendingDrains, new PendingRequest(resolve, reject));
    return promise;
  }

  get canWrite() {
    return this.#state === 'open' ? this.#broadcast[kCanWrite]() : null;
  }

  get signal() {
    if (this.#stopController === null) {
      this.#stopController = new AbortController();
      if (this.#stopped) this.#stopController.abort(this.#stopReason);
    }
    return this.#stopController.signal;
  }

  #canUseWriteFastPath(signal) {
    return !signal && this.#state === 'open' &&
        this.#broadcast[kCanWrite]();
  }

  write(chunk, options) {
    let converted;
    let signal;
    // Argument conversion errors reject the returned promise, as Web IDL
    // requires for operations returning a promise.
    try {
      converted = toWriterUint8Array(chunk);
      signal = getWriterSignal(options);
    } catch (err) {
      return PromiseReject(err);
    }
    // Fast path: no signal, writer open, buffer has space
    if (this.#canUseWriteFastPath(signal)) {
      const batch = snapshotByteView(converted);
      this.#broadcast[kWrite](batch);
      this.#totalBytes += batch.byteLength;
      return kResolvedPromise;
    }
    return this.#writeBatchSlow(snapshotByteView(converted), signal);
  }

  writev(chunks, options) {
    let batch;
    let signal;
    // Argument conversion errors reject the returned promise, as Web IDL
    // requires for operations returning a promise.
    try {
      batch = createEntry(convertChunks(chunks));
      signal = getWriterSignal(options);
    } catch (err) {
      return PromiseReject(err);
    }
    // Fast path: no signal, writer open, buffer has space
    if (this.#canUseWriteFastPath(signal)) {
      if (this.#state === 'open' && this.#broadcast[kWrite](batch)) {
        this.#totalBytes += batch.byteLength;
        return kResolvedPromise;
      }
      return this.#writeBatchSlow(batch, signal);
    }
    return this.#writeBatchSlow(batch, signal);
  }

  async #writeBatchSlow(batch, signal) {
    if (this.#state === 'errored') {
      throw this.#error;
    }
    if (this.#state !== 'open') {
      // A writer closed by Broadcast.cancel() rejects with the reason it
      // stopped, as pipeToSync() reports it from writer.signal.
      if (this.#stopped) throw this.#stopReason;
      throw new ERR_INVALID_STATE.TypeError('Writer is closed');
    }

    throwIfAborted(signal);

    if (this.#broadcast[kWrite](batch)) {
      this.#totalBytes += batch.byteLength;
      return;
    }

    const policy = this.#broadcast.backpressurePolicy;

    if (policy === 'strict') {
      if (this.#pendingWrites.length >= 1) {
        throw new ERR_INVALID_STATE.RangeError(
          'Backpressure violation: too many pending writes. ' +
          'Await each write() call to respect backpressure.');
      }
      return this.#createPendingWrite(batch, signal);
    }

    // 'unbounded' policy
    return this.#createPendingWrite(batch, signal);
  }

  writeSync(chunk) {
    const converted = toWriterUint8Array(chunk);
    if (this.#state !== 'open') return false;
    const batch = snapshotByteView(converted);
    if (this.#broadcast[kWrite](batch)) {
      this.#totalBytes += batch.byteLength;
      return true;
    }
    return false;
  }

  writevSync(chunks) {
    const converted = convertChunks(chunks);
    if (this.#state !== 'open') return false;
    const batch = createEntry(converted);
    if (this.#broadcast[kWrite](batch)) {
      this.#totalBytes += batch.byteLength;
      return true;
    }
    return false;
  }

  [kWriteBatchSync](chunks) {
    if (this.#state !== 'open') return false;
    const batch = createEntry(chunks);
    if (this.#broadcast[kWrite](batch)) {
      this.#totalBytes += batch.byteLength;
      return true;
    }
    return false;
  }

  [kWriteBatch](chunks, signal) {
    return this.#writeBatchSlow(createEntry(chunks), signal);
  }

  end(options) {
    let signal;
    // Argument conversion errors reject the returned promise, as Web IDL
    // requires for operations returning a promise.
    try {
      signal = getWriterSignal(options);
    } catch (err) {
      return PromiseReject(err);
    }
    if (this.#state === 'errored') return PromiseReject(this.#error);
    if (this.#state === 'closed') {
      // Closed by Broadcast.cancel(): the reason it stopped.
      if (this.#stopped) return PromiseReject(this.#stopReason);
      return PromiseResolve(this.#totalBytes);
    }
    if (isAborted(signal)) return PromiseReject(getAbortReason(signal));

    const endPromise = this.#getEndPromise();
    if (this.#state === 'open') {
      this.#state = 'closing';
      // Pending reads that can report the end do so before the drain
      // waiters are told that no more data can be written.
      this.#finishEndIfReady();
      this.#resolvePendingDrains(false);
    }

    return raceEndWithSignal(endPromise, signal);
  }

  endSync() {
    if (this.#state === 'closed') return this.#stopped ? -1 : this.#totalBytes;
    if (this.#state === 'errored' || this.#state === 'closing') return -1;

    this.#state = 'closing';
    this.#finishEndIfReady();
    this.#resolvePendingDrains(false);
    return this.#state === 'closed' ? this.#totalBytes : -1;
  }

  fail(reason) {
    if (this.#state === 'errored' || this.#state === 'closed') return;
    // Without a reason, fail with an AbortError, as a push() writer does.
    if (reason === undefined) {
      reason = lazyDOMException('This operation was aborted', 'AbortError');
    }
    this.#state = 'errored';
    this.#error = reason;
    this.#rejectPendingWrites(reason);
    this.#rejectPendingDrains(reason);
    this.#pendingEnd?.reject(reason);
    this.#broadcast[kAbort](reason);
    this.#stop(reason);
  }

  [SymbolAsyncDispose]() {
    if (this.#state === 'closing') return this.#getEndPromise();
    this.fail();
    return PromiseResolve();
  }

  [SymbolDispose]() {
    this.fail();
  }

  // `discarded`: whether the cancel discarded buffered data.
  [kCancelWriter](reason, discarded) {
    if (this.#state === 'closed' || this.#state === 'errored') return;
    // A closing writer whose data has not all been delivered: data buffered
    // or written after end() is discarded, so its end() does not report
    // success.
    const undelivered = this.#state === 'closing' &&
      (discarded || this.#pendingWrites.length > 0);
    this.#state = 'closed';
    // Pending writes reject with the cancel reason, or without one with a
    // TypeError, which is also the reason writer.signal aborts with.
    const error = reason !== undefined ? reason :
      new ERR_INVALID_STATE.TypeError('Broadcast was cancelled');
    this.#rejectPendingWrites(error);
    // end() rejects with that error too.
    if (undelivered) {
      this.#pendingEnd?.reject(error);
    } else {
      this.#pendingEnd?.resolve(this.#totalBytes);
    }
    this.#resolvePendingDrains(false);
    this.#stop(error);
  }

  // Record that the writer stopped accepting data for a reason other than
  // end(), and abort writer.signal if it has been created. Called last, once
  // the writer's state, pending writes, end promise and drain waiters are
  // updated, so that abort listeners observe the stopped writer.
  #stop(reason) {
    if (this.#stopped) return;
    this.#stopped = true;
    this.#stopReason = reason;
    this.#stopController?.abort(reason);
  }

  #getEndPromise() {
    this.#pendingEnd ??= PromiseWithResolvers();
    return this.#pendingEnd.promise;
  }

  #finishEndIfReady() {
    if (this.#state === 'closing' && this.#pendingWrites.length === 0) {
      this.#broadcast[kEnd]();
    }
  }

  #endDrained() {
    if (this.#state !== 'closing') return;
    this.#state = 'closed';
    this.#pendingEnd?.resolve(this.#totalBytes);
  }

  [kPendingWriteRemoved]() {
    this.#finishEndIfReady();
  }

  /**
   * Create a pending write promise, optionally racing against a signal.
   * If the signal fires, the entry is removed from pendingWrites and the
   * promise rejects. Signal listeners are cleaned up on normal resolution.
   * @returns {Promise<void>}
   */
  #createPendingWrite(batch, signal) {
    const promise = newPendingPromise();
    const resolve = takeResolve();
    const reject = takeReject();
    const entry = new PendingWrite(batch, resolve, reject);
    this.#pendingWrites.push(entry);
    if (signal) {
      wireBroadcastWriteSignal(entry, signal, resolve, reject, this);
    }
    return promise;
  }

  #resolvePendingWrites() {
    while (this.#pendingWrites.length > 0 && this.#broadcast[kCanWrite]()) {
      const pending = this.#pendingWrites.shift();
      try {
        validateBatchEntry(pending.batch);
        if (this.#broadcast[kWrite](pending.batch)) {
          this.#totalBytes += pending.batch.byteLength;
          pending.resolve();
        } else {
          this.#pendingWrites.unshift(pending);
          break;
        }
      } catch (error) {
        pending.reject(error);
      }
    }
    this.#finishEndIfReady();
  }

  #rejectPendingWrites(error) {
    while (this.#pendingWrites.length > 0) {
      this.#pendingWrites.shift().reject(error);
    }
  }

  #resolvePendingDrains(canWrite) {
    if (this.#pendingDrains.length === 0) return;
    const drains = this.#pendingDrains;
    this.#pendingDrains = [];
    for (let i = 0; i < drains.length; i++) {
      drains[i].resolve(canWrite);
    }
  }

  #rejectPendingDrains(error) {
    if (this.#pendingDrains.length === 0) return;
    const drains = this.#pendingDrains;
    this.#pendingDrains = [];
    for (let i = 0; i < drains.length; i++) {
      drains[i].reject(error);
    }
  }
}

function wireBroadcastWriteSignal(entry, signal, resolve, reject, self) {
  const onAbort = () => {
    const pendingWrites = getBroadcastPendingWrites(self);
    const idx = pendingWrites.indexOf(entry);
    if (idx !== -1) pendingWrites.removeAt(idx);
    entry.batch = null;
    reject(getAbortReason(signal));
    if (idx !== -1) self[kPendingWriteRemoved]();
  };
  entry.resolve = function() {
    removeAbortAlgorithm(signal, onAbort);
    entry.batch = null;
    resolve();
  };
  entry.reject = function(reason) {
    removeAbortAlgorithm(signal, onAbort);
    entry.batch = null;
    reject(reason);
  };
  addAbortAlgorithm(signal, onAbort);
}

// =============================================================================
// Public API
// =============================================================================

/**
 * Create a broadcast channel for push-model multi-consumer streaming.
 * @param {{ budget?: number, backpressure?: string, signal?: AbortSignal }} [options]
 * @returns {{ writer: Writer, broadcast: Broadcast }}
 */
function broadcast(options = { __proto__: null }) {
  options = converters.BroadcastOptions(options, {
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

  const broadcastImpl = new BroadcastImpl(opts);
  const writer = new BroadcastWriter(broadcastImpl);
  broadcastImpl.setWriter(writer);

  if (signal) {
    broadcastImpl[kSetFactorySignal](signal);
  }

  return { __proto__: null, writer, broadcast: broadcastImpl };
}

function callBroadcastProtocol(protocol, input, options) {
  const bc = FunctionPrototypeCall(protocol, input, options);
  if (bc === null || typeof bc !== 'object') {
    throw new ERR_INVALID_RETURN_VALUE(
      'an object', '[Symbol.for(\'Stream.broadcastProtocol\')]', bc);
  }
  return bc;
}

/**
 * Create a broadcast channel fed from `input`, and start writing `input` to
 * it.
 * @param {any} input
 * @param {object} [options]
 * @returns {{ writer: Writer, broadcast: Broadcast }}
 */
function createBroadcastFrom(input, options) {
  options = converters.BroadcastOptions(options, {
    __proto__: null,
    context: 'options',
  });
  const { signal } = options;
  // Already aborted: broadcast() cancels the broadcast with the abort reason,
  // and fails its writer. The input is not normalized.
  if (isAborted(signal)) return broadcast(options);

  const source = from(input);

  if (!isAsyncIterable(source) && !isSyncIterable(source)) {
    throw new ERR_INVALID_ARG_TYPE(
      'input', ['Broadcastable', 'AsyncIterable', 'Iterable'], input);
  }

  const result = broadcast(options);
  const controller = new AbortController();
  const onCancel = (reason) => {
    if (!isAborted(getControllerSignal(controller))) {
      abortSignal(getControllerSignal(controller), reason);
    }
  };
  result.broadcast[kOnCancel] = onCancel;

  const w = result.writer;
  // Batches of a sync source are read synchronously, as pipeTo() reads
  // them, while the writes succeed synchronously. With a 'drop-oldest' or
  // 'drop-newest' policy writes always do, so the whole source would be
  // written before any consumer reads: read it asynchronously.
  const policy = result.broadcast.backpressurePolicy;
  const readSync = policy === 'strict' || policy === 'unbounded';
  // Read as for await...of does, stopping once the broadcast is
  // cancelled or its signal aborts; see raceSignal().
  const abortState = { __proto__: null, aborted: false };
  const consume = async (iterator) => {
    const nextSyncBatch = readSync ? iterator[kNextSyncBatch] : undefined;
    // The first batch is read with next(), so that it is written after
    // Broadcast.from() has returned and its consumers have been created.
    let first = true;
    for (;;) {
      let chunks = nextSyncBatch !== undefined && !first ?
        FunctionPrototypeCall(nextSyncBatch, iterator) : undefined;
      first = false;
      if (chunks === undefined) {
        const result = await iterator.next();
        if (result.done || abortState.aborted) return;
        chunks = result.value;
      } else if (chunks === null) {
        return;
      }
      try {
        if (!w[kWriteBatchSync](chunks)) {
          await w[kWriteBatch](chunks, signal);
        }
      } catch (error) {
        // As for await closes the source when its body throws, ignoring
        // errors from closing it.
        if (!abortState.aborted) {
          try {
            await iterator.return?.();
          } catch {
            // The error writing the batch is thrown.
          }
        }
        throw error;
      }
      if (abortState.aborted) return;
    }
  };

  const pump = async () => {
    try {
      throwIfAborted(getControllerSignal(controller));
      if (isAsyncIterable(source)) {
        await raceSignal(source[SymbolAsyncIterator](), getControllerSignal(controller),
                         abortState, consume);
      } else if (isSyncIterable(source)) {
        for (const chunks of source) {
          throwIfAborted(getControllerSignal(controller));
          if (ArrayIsArray(chunks)) {
            if (!w.writevSync(chunks)) {
              await w.writev(chunks, signal ? { signal } : undefined);
            }
          } else if (!w.writeSync(chunks)) {
            await w.write(chunks, signal ? { signal } : undefined);
          }
        }
      }
      if (w.endSync() < 0) {
        await w.end(signal ? { signal } : undefined);
      }
    } catch (error) {
      if (!isAborted(getControllerSignal(controller))) {
        w.fail(error);
      }
    } finally {
      if (result.broadcast[kOnCancel] === onCancel) {
        result.broadcast[kOnCancel] = null;
      }
    }
  };

  const pumpPromise = PromisePrototypeThen(
    pump(), undefined, undefined);
  markPromiseAsHandled(pumpPromise);

  return result;
}

const Broadcast = {
  __proto__: null,
  from(input, options) {
    const protocol = getProtocolMethod(input, broadcastProtocol);
    if (protocol !== undefined) {
      return callBroadcastProtocol(protocol, input, options);
    }
    return createBroadcastFrom(input, options);
  },
};

/**
 * Create a broadcast channel fed from `input`, and return its Broadcast.
 * Unlike Broadcast.from(), the writer is not returned.
 * @param {any} input
 * @param {{ budget?: number, backpressure?: string, signal?: AbortSignal }} [options]
 * @returns {Broadcast}
 */
function broadcastFrom(input, options) {
  const protocol = getProtocolMethod(input, broadcastProtocol);
  if (protocol !== undefined) {
    return callBroadcastProtocol(protocol, input, options);
  }
  return createBroadcastFrom(input, options).broadcast;
}

module.exports = {
  Broadcast,
  broadcast,
  broadcastFrom,
};
