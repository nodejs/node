'use strict';

// New Streams API - Duplex Channel
//
// Creates a pair of connected channels where data written to one
// channel's writer appears in the other channel's readable.

const {
  PromiseResolve,
  SafePromiseAllReturnVoid,
  SymbolAsyncDispose,
  SymbolAsyncIterator,
} = primordials;

const {
  addAbortAlgorithm,
  getAbortReason,
  isAborted,
  lazyDOMException,
  removeAbortAlgorithm,
} = require('internal/util');

const {
  isConsumerReturnError,
  kCancelConsumer,
  push,
} = require('internal/streams/iter/push');
const {
  converters,
} = require('internal/streams/iter/webidl');
const { validateBudget } = require('internal/streams/iter/utils');

/**
 * Create a pair of connected duplex channels for bidirectional communication.
 * @param {{ budget?: number, backpressure?: string, signal?: AbortSignal,
 *           a?: object, b?: object }} [options]
 * @returns {[DuplexChannel, DuplexChannel]}
 */
function duplex(options = { __proto__: null }) {
  options = converters.DuplexOptions(options, {
    __proto__: null,
    context: 'options',
  });
  const { budget, backpressure, signal, a, b } = options;
  // A shared budget is validated even if both directions override it.
  if (budget !== undefined) validateBudget(budget);

  // Channel A writes to B's readable (A->B direction).
  // Signal is NOT passed to push() -- we handle abort via close() below.
  const { writer: aWriter, readable: bReadable } = push({
    budget: a?.budget ?? budget,
    backpressure: a?.backpressure ?? backpressure,
  });

  // Channel B writes to A's readable (B->A direction)
  const { writer: bWriter, readable: aReadable } = push({
    budget: b?.budget ?? budget,
    backpressure: b?.backpressure ?? backpressure,
  });

  let cleanupSignal;
  const onClose = () => cleanupSignal?.();
  const channelA = createDuplexChannel(aWriter, aReadable, onClose);
  const channelB = createDuplexChannel(bWriter, bReadable, onClose);

  // Signal handler: fail both writers with the abort reason so consumers
  // see the error. This is an error-path shutdown, not a clean close.
  if (signal) {
    const abortBoth = () => {
      const reason = getAbortReason(signal);
      aWriter.fail(reason);
      bWriter.fail(reason);
      cleanupSignal?.();
    };
    cleanupSignal = () => {
      removeAbortAlgorithm(signal, abortBoth);
      cleanupSignal = undefined;
    };
    if (isAborted(signal)) {
      abortBoth();
    } else {
      addAbortAlgorithm(signal, abortBoth);
    }
  }

  return [channelA, channelB];
}

function createDuplexChannel(writer, readable, onClose) {
  // A push readable has one shared consumer state. Keeping an iterator from
  // creation lets close() terminate that state even if no caller has iterated.
  const closeIterator = readable[SymbolAsyncIterator]();
  let closePromise;
  let aborted = false;

  return {
    __proto__: null,
    get writer() { return writer; },
    get readable() { return readable; },
    close() {
      // Once close() has been called, later calls return its promise, even
      // after abort().
      if (closePromise !== undefined) return closePromise;
      // After abort(), closing (e.g. by `await using`) does not throw.
      if (aborted) return PromiseResolve();
      closePromise = closeDuplexChannel(writer, closeIterator, onClose);
      return closePromise;
    },
    abort(reason) {
      if (aborted) return PromiseResolve();
      aborted = true;
      if (reason === undefined) {
        reason = lazyDOMException('This operation was aborted', 'AbortError');
      }
      // Errors this end's writer: data it already buffered is still read by
      // the other end before the error, and a pending close() rejects.
      writer.fail(reason);
      // Stop reading, and error the other end's writer with the reason.
      closeIterator[kCancelConsumer](reason);
      onClose();
      return PromiseResolve();
    },
    [SymbolAsyncDispose]() {
      return this.close();
    },
  };
}

async function closeDuplexChannel(writer, closeIterator, onClose) {
  try {
    const result = writer.endSync();
    const endPromise = result < 0 ? writer.end() : undefined;
    const returnPromise = closeIterator.return();

    if (endPromise !== undefined) {
      try {
        await SafePromiseAllReturnVoid([endPromise, returnPromise]);
      } catch (error) {
        if (!isConsumerReturnError(error)) throw error;
      }
    } else {
      await returnPromise;
    }
  } finally {
    onClose();
  }
}

module.exports = {
  duplex,
};
