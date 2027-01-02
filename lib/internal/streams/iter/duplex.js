'use strict';

// New Streams API - Duplex Channel
//
// Creates a pair of connected channels where data written to one
// channel's writer appears in the other channel's readable.

const {
  PromiseResolve,
  SafePromiseAllReturnVoid,
  SymbolAsyncDispose,
} = primordials;

const {
  addAbortAlgorithm,
  getAbortReason,
  isAborted,
  lazyDOMException,
  removeAbortAlgorithm,
} = require('internal/util');

const {
  PushQueue,
  PushReadable,
  PushWriter,
  isConsumerReturnError,
} = require('internal/streams/iter/push');
const {
  converters,
} = require('internal/streams/iter/webidl');
const {
  kPushDefaultBudget,
  validateBudget,
} = require('internal/streams/iter/utils');

function createChannel(writer, readable, peerQueue, onClose) {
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
      closePromise = closeDuplexChannel(writer, peerQueue, onClose);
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
      peerQueue.consumerCancel(reason);
      onClose?.();
      return PromiseResolve();
    },
    [SymbolAsyncDispose]() {
      return this.close();
    },
  };
}

/**
 * Create a pair of connected duplex channels for bidirectional communication.
 * @param {{ budget?: number, backpressure?: string, signal?: AbortSignal,
 *           a?: object, b?: object }} [options]
 * @returns {[DuplexChannel, DuplexChannel]}
 */
function duplex(options = undefined) {
  let budget = kPushDefaultBudget;
  let backpressure = 'strict';
  let signal;
  let a;
  let b;

  if (options !== undefined) {
    options = converters.DuplexOptions(options, {
      __proto__: null,
      context: 'options',
    });
    ({ budget, backpressure, signal, a, b } = options);
    // A shared budget is validated even if both directions override it.
    if (budget !== undefined) {
      validateBudget(budget);
    } else {
      budget = kPushDefaultBudget;
    }
  }

  // Channel A writes to B's readable (A->B direction).
  // Signal is NOT passed to PushQueue -- abort is handled by failing both
  // writers below.
  const aQueue = new PushQueue(
    a?.budget ?? budget,
    a?.backpressure ?? backpressure,
  );
  const bQueue = new PushQueue(
    b?.budget ?? budget,
    b?.backpressure ?? backpressure,
  );
  const aWriter = new PushWriter(aQueue);
  const bWriter = new PushWriter(bQueue);

  let cleanupSignal;
  let onClose;
  if (signal) {
    if (isAborted(signal)) {
      const reason = getAbortReason(signal);
      aWriter.fail(reason);
      bWriter.fail(reason);
    } else {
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
      onClose = () => cleanupSignal?.();
      addAbortAlgorithm(signal, abortBoth);
    }
  }

  return [
    createChannel(aWriter, new PushReadable(bQueue), bQueue, onClose),
    createChannel(bWriter, new PushReadable(aQueue), aQueue, onClose),
  ];
}

async function returnPeer(peerQueue) {
  peerQueue.consumerReturn();
}

async function closeDuplexChannel(writer, peerQueue, onClose) {
  try {
    const result = writer.endSync();
    const endPromise = result < 0 ? writer.end() : undefined;
    const returned = returnPeer(peerQueue);

    if (endPromise !== undefined) {
      try {
        await SafePromiseAllReturnVoid([endPromise, returned]);
      } catch (error) {
        if (!isConsumerReturnError(error)) throw error;
      }
    } else {
      await returned;
    }
  } finally {
    onClose?.();
  }
}

module.exports = {
  duplex,
};
