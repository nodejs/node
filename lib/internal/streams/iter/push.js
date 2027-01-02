'use strict';

// New Streams API - Push Stream Implementation
//
// Creates a bonded pair of writer and async iterable for push-based streaming
// with built-in backpressure.

const {
  ArrayPrototypePush,
  ObjectFreeze,
  PromisePrototypeThen,
  PromiseReject,
  PromiseResolve,
  PromiseWithResolvers,
  SafeWeakSet,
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
  codes: {
    ERR_INVALID_STATE,
  },
} = require('internal/errors');
const { AbortController } = require('internal/abort_controller');

const {
  drainableProtocol,
  kValidatedSource,
} = require('internal/streams/iter/types');

const {
  IterResult,
  PendingRequest,
  PendingWrite,
  QueuedThrow,
  kPushDefaultBudget,
  kResolvedPromise,
  createEntry,
  onSignalAbort,
  toWriterUint8Array,
  convertChunks,
  getWriterSignal,
  parsePullArgs,
  snapshotByteView,
  validateBatchEntry,
  validateBudget,
  validateByteView,
  newPendingPromise,
  takeReject,
  takeResolve,
} = require('internal/streams/iter/utils');
const {
  converters,
} = require('internal/streams/iter/webidl');

const {
  kCancelConsumer,
  pullWithConsumerCleanup,
} = require('internal/streams/iter/pull');

const {
  RingBuffer,
} = require('internal/streams/iter/ringbuffer');

const consumerReturnErrors = new SafeWeakSet();

function isConsumerReturnError(error) {
  return consumerReturnErrors.has(error);
}

function raceEndWithSignal(promise, signal) {
  if (!signal) return promise;
  if (isAborted(signal)) return PromiseReject(getAbortReason(signal));

  const {
    promise: signaledPromise,
    resolve,
    reject,
  } = PromiseWithResolvers();
  const onAbort = () => reject(getAbortReason(signal));

  addAbortAlgorithm(signal, onAbort);
  PromisePrototypeThen(
    promise,
    (value) => {
      removeAbortAlgorithm(signal, onAbort);
      resolve(value);
    },
    (reason) => {
      removeAbortAlgorithm(signal, onAbort);
      reject(reason);
    },
  );
  return signaledPromise;
}

// =============================================================================
// PushQueue - Internal Queue with Chunk-Based Backpressure
// =============================================================================

class PushQueue {
  /** Buffered chunks (each slot is from one write/writev call) */
  #slots = null;
  /** Pending writes waiting for buffer space */
  #pendingWrites = null;
  /** Pending reads waiting for data */
  #pendingReads = null;
  /** Pending drains waiting for backpressure to clear */
  #pendingDrains = null;
  /** Writer state: 'open' | 'closing' | 'closed' | 'errored' */
  #writerState = 'open';
  /** Consumer state: 'active' | 'returned' */
  #consumerState = 'active';
  /** Error that closed the writer */
  #writerError;
  /** Total bytes written */
  #bytesWritten = 0;
  /** Pending end promise (resolves when consumer drains past end sentinel) */
  #pendingEnd = null;
  /** AbortController behind writer.signal, created on first access */
  #stopController = null;
  /** Whether the writer stopped for a reason other than end() */
  #stopped = false;
  #stopReason;

  /** Configuration */
  #budget;
  #backpressure;
  #signal;
  #abortHandler;
  /** Cumulative byte size of buffered batches */
  #bufferedBytes = 0;

  constructor(budget = kPushDefaultBudget, backpressure = 'strict', signal) {
    validateBudget(budget);
    this.#budget = budget;
    this.#backpressure = backpressure;
    this.#signal = signal;
    this.#abortHandler = undefined;

    if (signal) {
      this.#abortHandler = () => {
        this.fail(getAbortReason(this.#signal));
      };
      onSignalAbort(signal, this.#abortHandler);
    }
  }

  // ===========================================================================
  // Writer Methods
  // ===========================================================================

  /**
   * Check whether the slots buffer has capacity.
   * Returns null if writer is closed/errored or consumer has terminated.
   * @returns {boolean | null}
   */
  get canWrite() {
    if (this.#writerState !== 'open' || this.#consumerState !== 'active') {
      return null;
    }
    if (this.#bufferedBytes >= this.#budget) {
      return false;
    }
    return true;
  }

  get signal() {
    return this.#signal;
  }

  /**
   * The writer's signal, created on first access. It aborts when the writer
   * stops accepting data for a reason other than end(): see #stop().
   * @returns {AbortSignal}
   */
  get writerSignal() {
    if (this.#stopController === null) {
      this.#stopController = new AbortController();
      if (this.#stopped) this.#stopController.abort(this.#stopReason);
    }
    return this.#stopController.signal;
  }

  /**
   * Check if a sync write would be accepted.
   * @returns {boolean}
   */
  canWriteSync() {
    if (this.#writerState !== 'open') return false;
    if (this.#consumerState !== 'active') return false;
    if ((this.#backpressure === 'strict' ||
          this.#backpressure === 'unbounded') &&
        this.#bufferedBytes >= this.#budget) {
      return false;
    }
    return true;
  }

  /**
   * Write chunks synchronously if possible.
   * Returns true if write completed, false if buffer is full.
   * @returns {boolean}
   */
  // `entry` is a BatchEntry, or for a single chunk a FixedByteView (see
  // createEntry()).
  writeSync(entry) {
    if (this.#writerState !== 'open') return false;
    if (this.#consumerState !== 'active') return false;

    return this.#writeEntry(entry);
  }

  #writeEntry(entry) {
    const batchSize = entry.byteLength;

    // Skip empty chunks -- zero-byte writes would accumulate infinitely
    // without ever triggering backpressure under a byte-budget model.
    if (batchSize === 0) return true;

    if (this.#bufferedBytes >= this.#budget) {
      switch (this.#backpressure) {
        case 'strict':
          return false;
        case 'unbounded':
          return false;
        case 'drop-oldest':
          while (this.#bufferedBytes >= this.#budget &&
                 this.#slots !== null &&
                 this.#slots.length > 0) {
            const evicted = this.#slots.shift();
            this.#bufferedBytes -= evicted.byteLength;
          }
          break;
        case 'drop-newest':
          // Discard this write, but return true
          this.#bytesWritten += batchSize;
          return true;
      }
    }

    (this.#slots ??= new RingBuffer()).push(entry);
    this.#bufferedBytes += batchSize;
    this.#bytesWritten += batchSize;

    this.#resolvePendingReads();
    // After drop-oldest, evicting a large chunk may bring us under budget.
    // Resolve pending drains so writers waiting on backpressure can proceed.
    if (this.#bufferedBytes < this.#budget) {
      this.#resolvePendingDrains(true);
    }
    return true;
  }

  /**
   * Write chunks asynchronously.
   * If signal is provided, a write blocked on backpressure will reject
   * immediately when the signal fires. The cancelled write is removed from
   * pendingWrites so it does not occupy a slot. The queue itself is NOT put
   * into an error state - this is per-operation cancellation, not terminal
   * failure.
   * @returns {Promise<void>}
   */
  async writeAsync(entry, signal) {
    // Check writer state before signal (spec order: state, then signal)
    if (this.#writerState === 'closed') {
      throw new ERR_INVALID_STATE.TypeError('Writer is closed');
    }
    if (this.#writerState === 'closing') {
      throw new ERR_INVALID_STATE.TypeError('Writer is closing');
    }
    if (this.#writerState === 'errored') {
      throw this.#writerError;
    }
    if (this.#consumerState !== 'active') {
      throw new ERR_INVALID_STATE.TypeError('Stream closed by consumer');
    }

    // Check for pre-aborted signal (after state checks per spec)
    throwIfAborted(signal);

    if (this.#writeEntry(entry)) {
      return;
    }

    // Buffer is full
    switch (this.#backpressure) {
      case 'strict':
        if (this.#pendingWrites !== null && this.#pendingWrites.length >= 1) {
          throw new ERR_INVALID_STATE.RangeError(
            'Backpressure violation: too many pending writes. ' +
            'Await each write() call to respect backpressure.');
        }
        return this.#createPendingWrite(entry, signal);
      case 'unbounded':
        return this.#createPendingWrite(entry, signal);
      default:
        throw new ERR_INVALID_STATE(
          'Unexpected: writeSync should have handled non-strict policy');
    }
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
    (this.#pendingWrites ??= new RingBuffer()).push(entry);

    if (signal) {
      const onAbort = () => {
        // Remove from queue so it doesn't occupy a slot
        const idx = this.#pendingWrites.indexOf(entry);
        if (idx !== -1) {
          this.#pendingWrites.removeAt(idx);
          this.#resolvePendingReads();
        }
        reject(getAbortReason(signal));
      };

      // Wrap resolve/reject to clean up signal listener
      entry.resolve = function() {
        removeAbortAlgorithm(signal, onAbort);
        resolve();
      };
      entry.reject = function(reason) {
        removeAbortAlgorithm(signal, onAbort);
        reject(reason);
      };

      addAbortAlgorithm(signal, onAbort);
    }

    return promise;
  }

  /**
   * Signal end of stream. Returns total bytes written.
   * @returns {number}
   */
  end() {
    if (this.#writerState === 'errored') {
      return -2; // Signal to reject with stored error
    }
    if (this.#writerState === 'closing') {
      return -3; // Signal to PushWriter: wait for drain to complete
    }
    if (this.#writerState === 'closed') {
      return this.#bytesWritten; // Idempotent
    }

    // If there is no accepted work to drain, close immediately. A pending
    // read reports the end before the drain waiters are told that no more
    // data can be written.
    if (!this.#hasQueuedData()) {
      this.#writerState = 'closed';
      this.#cleanup();
      this.#resolvePendingReads();
      this.#resolvePendingDrains(false);
      return this.#bytesWritten;
    }

    // Accepted work remains: close after it drains and the consumer pulls EOF.
    this.#writerState = 'closing';
    this.#resolvePendingDrains(false);
    return -3; // Signal to PushWriter: create deferred end promise
  }

  /**
   * Called when the consumer pulls past all accepted data while the writer is
   * closing. Transitions to 'closed' and resolves the pending end promise.
   */
  endDrained() {
    if (this.#writerState !== 'closing' || this.#hasQueuedData()) {
      return;
    }
    this.#writerState = 'closed';
    this.#cleanup();
    if (this.#pendingEnd) {
      this.#pendingEnd.resolve(this.#bytesWritten);
      this.#pendingEnd = null;
    }
  }

  /**
   * Put queue into terminal error state.
   * No-op if errored or closed (fully drained).
   * If closing (draining), short-circuits the drain.
   */
  fail(reason) {
    if (this.#writerState === 'errored' || this.#writerState === 'closed') {
      return;
    }

    const wasClosing = this.#writerState === 'closing';
    this.#writerState = 'errored';
    this.#writerError = reason;
    this.#cleanup();
    // Settle the reads, then the pending writes, the end promise and the
    // drain waiters, as when the consumer stops.
    this.#rejectPendingReads(this.#writerError);
    this.#rejectPendingWrites(this.#writerError);

    if (wasClosing) {
      // Short-circuit the graceful drain: reject the pending end promise
      if (this.#pendingEnd) {
        this.#pendingEnd.reject(this.#writerError);
        this.#pendingEnd = null;
      }
    }
    this.#rejectPendingDrains(this.#writerError);
    this.#stop(reason);
  }

  get totalBytesWritten() {
    return this.#bytesWritten;
  }

  get error() {
    return this.#writerError;
  }

  get backpressurePolicy() {
    return this.#backpressure;
  }

  get writerState() {
    return this.#writerState;
  }

  getPendingEndPromise() {
    if (this.#pendingEnd === null) {
      const { promise, resolve, reject } = PromiseWithResolvers();
      this.#pendingEnd = { __proto__: null, promise, resolve, reject };
    }
    return this.#pendingEnd.promise;
  }

  /**
   * Wait for backpressure to clear (canWrite becomes true).
   * @returns {Promise<void>}
   */
  waitForDrain() {
    const promise = newPendingPromise();
    const resolve = takeResolve();
    const reject = takeReject();
    ArrayPrototypePush(this.#pendingDrains ??= [], new PendingRequest(resolve, reject));
    return promise;
  }

  // ===========================================================================
  // Consumer Methods
  // ===========================================================================

  // Whether a read is waiting for data.
  get hasPendingReads() {
    return this.#pendingReads !== null && this.#pendingReads.length > 0;
  }

  async read() {
    // After the consumer's return() or throw(), reads report the end.
    if (this.#consumerState !== 'active') {
      return new IterResult(true, undefined);
    }

    // If there's data in the buffer, return it immediately
    if (this.#slots !== null && this.#slots.length > 0) {
      const result = this.#drain();
      this.#resolvePendingWrites();
      return new IterResult(false, result);
    }

    // Buffer empty and writer closing = drain complete
    if (this.#writerState === 'closing') {
      this.endDrained();
      return new IterResult(true, undefined);
    }

    if (this.#writerState === 'closed') {
      return new IterResult(true, undefined);
    }

    if (this.#writerState === 'errored') {
      throw this.#writerError;
    }

    const promise = newPendingPromise();
    const resolve = takeResolve();
    const reject = takeReject();
    (this.#pendingReads ??= new RingBuffer()).push(new PendingRequest(resolve, reject));
    return promise;
  }

  // Stop reading as consumerReturn() does, but error the writer, its pending
  // writes and its drain waiters with `error`.
  consumerCancel(error) {
    if (this.#consumerState !== 'active') return;
    this.#consumerState = 'returned';
    this.#resolvePendingReads();
    const stopped = this.#terminateWriterFromConsumer(error);
    this.#rejectPendingDrains(error);
    if (stopped) this.#stop(error);
  }

  consumerReturn() {
    if (this.#consumerState !== 'active') return;
    this.#consumerState = 'returned';
    this.#resolvePendingReads();
    // Only allocate the error when the writer will actually receive it.
    let error;
    if (this.#writerState === 'open' ||
        (this.#writerState === 'closing' && this.#hasQueuedData())) {
      error = new ERR_INVALID_STATE.TypeError('Stream closed by consumer');
      consumerReturnErrors.add(error);
    }
    const stopped = this.#terminateWriterFromConsumer(error);
    // Resolve pending drains with false - no more data will be consumed
    this.#resolvePendingDrains(false);
    if (stopped) this.#stop(error);
  }

  // ===========================================================================
  // Private Methods
  // ===========================================================================

  #hasQueuedData() {
    return (this.#slots !== null && this.#slots.length > 0) ||
           (this.#pendingWrites !== null && this.#pendingWrites.length > 0);
  }

  #drain() {
    try {
      if (this.#slots.length === 1) {
        const entry = this.#slots.shift();
        const result = entry.views === undefined ?
          [validateByteView(entry)] : validateBatchEntry(entry);
        this.#bufferedBytes = 0;
        return result;
      }

      // The chunks of every entry, validated straight into one batch.
      const result = [];
      for (let i = 0; i < this.#slots.length; i++) {
        const entry = this.#slots.get(i);
        const views = entry.views;
        if (views === undefined) {
          result[result.length] = validateByteView(entry);
          continue;
        }
        for (let j = 0; j < views.length; j++) {
          result[result.length] = validateByteView(views[j]);
        }
      }
      this.#slots.clear();
      this.#bufferedBytes = 0;
      return result;
    } catch (error) {
      this.#slots.clear();
      this.#bufferedBytes = 0;
      this.fail(error);
      throw error;
    }
  }

  // Returns true if this errored the writer: the caller then stops it (see
  // #stop()) once the drain waiters are settled.
  #terminateWriterFromConsumer(error) {
    // The writer is closing and every batch it accepted has been read: the
    // data has all been delivered, so the writer closes, and its end()
    // resolves with the byte count, as when the consumer reads the end.
    if (this.#writerState === 'closing' && !this.#hasQueuedData()) {
      this.endDrained();
      return false;
    }
    this.#slots?.clear();
    this.#bufferedBytes = 0;
    let errored = false;
    if (this.#writerState === 'open' || this.#writerState === 'closing') {
      this.#writerState = 'errored';
      this.#writerError = error;
      errored = true;
    }
    this.#cleanup();
    this.#rejectPendingWrites(error);
    if (this.#pendingEnd) {
      this.#pendingEnd.reject(error);
      this.#pendingEnd = null;
    }
    return errored;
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

  #resolvePendingReads() {
    while (this.#pendingReads !== null && this.#pendingReads.length > 0) {
      if (this.#consumerState === 'returned') {
        const pending = this.#pendingReads.shift();
        pending.resolve(new IterResult(true, undefined));
      } else if (this.#slots !== null && this.#slots.length > 0) {
        const pending = this.#pendingReads.shift();
        try {
          const result = this.#drain();
          this.#resolvePendingWrites();
          pending.resolve(new IterResult(false, result));
        } catch (error) {
          pending.reject(error);
        }
      } else if (this.#writerState === 'closing' && !this.#hasQueuedData()) {
        this.endDrained();
        const pending = this.#pendingReads.shift();
        pending.resolve(new IterResult(true, undefined));
      } else if (this.#writerState === 'closed') {
        const pending = this.#pendingReads.shift();
        pending.resolve(new IterResult(true, undefined));
      } else if (this.#writerState === 'errored') {
        const pending = this.#pendingReads.shift();
        pending.reject(this.#writerError);
      } else {
        break;
      }
    }
  }

  #resolvePendingWrites() {
    while (this.#pendingWrites !== null &&
           this.#pendingWrites.length > 0 &&
           this.#bufferedBytes < this.#budget) {
      const pending = this.#pendingWrites.shift();
      try {
        checkEntry(pending.batch);
        (this.#slots ??= new RingBuffer()).push(pending.batch);
        this.#bufferedBytes += pending.batch.byteLength;
        this.#bytesWritten += pending.batch.byteLength;
        pending.resolve();
      } catch (error) {
        pending.reject(error);
      }
    }

    if (this.#bufferedBytes < this.#budget) {
      this.#resolvePendingDrains(true);
    }
  }

  #resolvePendingDrains(canWrite) {
    if (this.#pendingDrains === null) return;
    const drains = this.#pendingDrains;
    this.#pendingDrains = null;
    for (let i = 0; i < drains.length; i++) {
      drains[i].resolve(canWrite);
    }
  }

  #rejectPendingDrains(error) {
    if (this.#pendingDrains === null) return;
    const drains = this.#pendingDrains;
    this.#pendingDrains = null;
    for (let i = 0; i < drains.length; i++) {
      drains[i].reject(error);
    }
  }

  #rejectPendingReads(error) {
    if (this.#pendingReads === null) return;
    while (this.#pendingReads.length > 0) {
      this.#pendingReads.shift().reject(error);
    }
  }

  #rejectPendingWrites(error) {
    if (this.#pendingWrites === null) return;
    while (this.#pendingWrites.length > 0) {
      this.#pendingWrites.shift().reject(error);
    }
  }

  #cleanup() {
    if (this.#signal && this.#abortHandler) {
      removeAbortAlgorithm(this.#signal, this.#abortHandler);
      this.#abortHandler = undefined;
    }
  }
}

// Check that the chunks of a buffered entry still have the byteLength they
// were accepted with, as validateBatchEntry() does, without collecting them.
function checkEntry(entry) {
  const views = entry.views;
  if (views === undefined) {
    validateByteView(entry);
    return;
  }
  for (let i = 0; i < views.length; i++) validateByteView(views[i]);
}

// =============================================================================
// PushWriter Implementation
// =============================================================================

class PushWriter {
  #queue;

  constructor(queue) {
    this.#queue = queue;
  }

  [drainableProtocol]() {
    const canWrite = this.canWrite;
    if (canWrite === null) return null;
    if (canWrite) return PromiseResolve(true);
    return this.#queue.waitForDrain();
  }

  get canWrite() {
    return this.#queue.canWrite;
  }

  get signal() {
    return this.#queue.writerSignal;
  }

  write(chunk, options) {
    let entry;
    let signal;
    // Argument conversion errors reject the returned promise, as Web IDL
    // requires for operations returning a promise.
    try {
      entry = snapshotByteView(toWriterUint8Array(chunk));
      signal = getWriterSignal(options);
    } catch (err) {
      return PromiseReject(err);
    }
    if (!signal && this.#queue.canWriteSync()) {
      this.#queue.writeSync(entry);
      return kResolvedPromise;
    }
    return this.#queue.writeAsync(entry, signal);
  }

  writev(chunks, options) {
    let entry;
    let signal;
    // Argument conversion errors reject the returned promise, as Web IDL
    // requires for operations returning a promise.
    try {
      entry = createEntry(convertChunks(chunks));
      signal = getWriterSignal(options);
    } catch (err) {
      return PromiseReject(err);
    }
    if (!signal && this.#queue.writeSync(entry)) {
      return kResolvedPromise;
    }
    return this.#queue.writeAsync(entry, signal);
  }

  writeSync(chunk) {
    return this.#queue.writeSync(snapshotByteView(toWriterUint8Array(chunk)));
  }

  writevSync(chunks) {
    return this.#queue.writeSync(createEntry(convertChunks(chunks)));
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
    const state = this.#queue.writerState;
    if (state === 'errored') return PromiseReject(this.#queue.error);
    if (state === 'closed') {
      return PromiseResolve(this.#queue.totalBytesWritten);
    }
    if (isAborted(signal)) return PromiseReject(getAbortReason(signal));

    const result = this.#queue.end();
    if (result === -2) {
      // Errored: reject with stored error
      return PromiseReject(this.#queue.error);
    }
    if (result === -3) {
      return raceEndWithSignal(this.#queue.getPendingEndPromise(), signal);
    }
    // >= 0: byte count (immediate close or idempotent)
    return PromiseResolve(result);
  }

  endSync() {
    const result = this.#queue.end();
    if (result === -2) return -1; // Errored
    if (result === -3) return -1; // Buffer not empty, can't wait
    return result;
  }

  fail(reason) {
    // Without a reason, fail with an AbortError, as DuplexChannel abort()
    // does, so that writes, consumers and writer.signal see an error.
    if (reason === undefined) {
      reason = lazyDOMException('This operation was aborted', 'AbortError');
    }
    this.#queue.fail(reason);
  }

  [SymbolAsyncDispose]() {
    const state = this.#queue.writerState;
    if (state === 'closing') {
      return this.#queue.getPendingEndPromise();
    }
    if (state === 'open') {
      this.fail();
    }
    return PromiseResolve();
  }

  [SymbolDispose]() {
    this.fail();
  }
}

// =============================================================================
// Readable Implementation
// =============================================================================

async function readNext(queue) {
  return queue.read();
}

// throw() once no read is pending: the consumer stops as by return(), which
// cancels the writer without an error, and the throw() rejects.
function stopForThrow(queue, error) {
  queue.consumerReturn();
  return PromiseReject(error);
}

// Fast-mode constructors with frozen empty null-prototype objects.
// Own static-key methods preserve names and allow detaching/overriding.
function PushIterator(methods) {
  this.next = methods.next;
  this.return = methods.return;
  this.throw = methods.throw;
  this[kCancelConsumer] = methods['[kCancelConsumer]'];
}
PushIterator.prototype = ObjectFreeze({ __proto__: null });

function PushReadable(queue) {
  // The promise of the last next() call (reads settle in order), and the
  // throw() waiting for it, if any: see QueuedThrow.
  let lastNext = null;
  let queuedThrow = null;
  const methods = {
    '[Symbol.asyncIterator]'() {
      return new PushIterator({
        next() {
          if (queuedThrow?.waiting) return queuedThrow.next();
          lastNext = readNext(queue);
          return lastNext;
        },
        // A throw() waiting for the pending reads, which this settles,
        // then rejects with its argument.
        async return(value) {
          queue.consumerReturn();
          return new IterResult(true, value);
        },
        // Waits for the pending reads, then stops as return() does.
        throw(error) {
          if (queuedThrow?.waiting || queue.hasPendingReads) {
            queuedThrow ??= new QueuedThrow(
              (error) => stopForThrow(queue, error));
            return queuedThrow.throw(error, lastNext);
          }
          return stopForThrow(queue, error);
        },
        '[kCancelConsumer]'(reason) {
          queue.consumerCancel(reason);
        },
      });
    },
  };
  // The batches read are validated already: from() and pipeTo() can read
  // them without normalizing them again.
  this[kValidatedSource] = true;
  this[SymbolAsyncIterator] = methods['[Symbol.asyncIterator]'];
}
PushReadable.prototype = ObjectFreeze({ __proto__: null });

function PushResult(writer, readable) {
  this.writer = writer;
  this.readable = readable;
}
PushResult.prototype = ObjectFreeze({ __proto__: null });

// =============================================================================
// Stream.push() Factory
// =============================================================================

/**
 * Create a push stream with optional transforms and options.
 * @param {...(Function|object)} args - Transforms, then options (optional)
 * @returns {{ writer: Writer, readable: AsyncIterable<Uint8Array[]> }}
 */
function push(...args) {
  if (args.length === 0) {
    const queue = new PushQueue();
    return new PushResult(new PushWriter(queue), new PushReadable(queue));
  }

  const { transforms, options } = parsePullArgs(args);
  let queue;
  if (options === undefined) {
    queue = new PushQueue();
  } else {
    const converted = converters.PushStreamOptions(options, {
      __proto__: null,
      context: 'options',
    });
    queue = new PushQueue(
      converted.budget,
      converted.backpressure,
      converted.signal,
    );
  }
  const writer = new PushWriter(queue);
  const rawReadable = new PushReadable(queue);

  // Apply transforms lazily if provided
  const readable = transforms.length > 0 ?
    pullWithConsumerCleanup(rawReadable, transforms, queue.signal) :
    rawReadable;

  return new PushResult(writer, readable);
}

module.exports = {
  PushQueue,
  PushReadable,
  PushWriter,
  isConsumerReturnError,
  push,
};
