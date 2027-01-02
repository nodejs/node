'use strict';

const {
  Boolean,
  ReflectApply,
  Symbol,
} = primordials;

const { Buffer } = require('buffer');
const dc = require('diagnostics_channel');
const { errorMonitor } = require('events');
const {
  BoundedSlabBuffer,
  HttpUpgradePreludeSkipper,
  WebSocketFrameParser,
  hasWebSocketHeader,
  kDefaultMaxObservedFrameBytes,
} = require('internal/http/websocket_frame_parser');
const {
  isAnyArrayBuffer,
  isArrayBufferView,
} = require('internal/util/types');

const onClientRequestUpgradeChannel = dc.channel('http.client.request.upgrade');
const onClientFrameReceivedChannel = dc.channel('websocket.client.frameReceived');
const onClientFrameSentChannel = dc.channel('websocket.client.frameSent');
const onServerRequestUpgradeChannel = dc.channel('http.server.request.upgrade');
const onServerFrameReceivedChannel = dc.channel('websocket.server.frameReceived');
const onServerFrameSentChannel = dc.channel('websocket.server.frameSent');

const kObserverState = Symbol('kObserverState');
const kWebSocketSkippedSeq = Symbol('kWebSocketSkippedSeq');
const kMaxPendingServerInboundBytes = 64 * 1024;

function isObservableClientWebSocketUpgrade(response) {
  return response?.statusCode === 101 &&
    hasWebSocketHeader(response.headers?.upgrade);
}

function toBuffer(chunk, encoding, defaultEncoding) {
  if (chunk == null) {
    return null;
  }

  if (typeof chunk === 'string') {
    const resolvedEncoding = (typeof encoding === 'string' && encoding.length > 0) ?
      encoding :
      defaultEncoding;
    return (typeof resolvedEncoding === 'string' && resolvedEncoding.length > 0) ?
      Buffer.from(chunk, resolvedEncoding) :
      Buffer.from(chunk);
  }

  if (isArrayBufferView(chunk)) {
    return Buffer.from(chunk.buffer, chunk.byteOffset, chunk.byteLength);
  }

  if (isAnyArrayBuffer(chunk)) {
    return Buffer.from(chunk);
  }

  return null;
}

function recordSkippedDataFrame(request, direction, frame) {
  if (request == null || (frame.opcode & 0x08) !== 0) {
    return;
  }
  let tracker = request[kWebSocketSkippedSeq];
  if (tracker === undefined) {
    tracker = {
      sent: { data: 0, compressed: 0 },
      received: { data: 0, compressed: 0 },
    };
    request[kWebSocketSkippedSeq] = tracker;
  }
  tracker[direction].data++;
  if (frame.compressed) {
    tracker[direction].compressed++;
  }
}

class WebSocketObserver {
  constructor({
    request,
    response,
    socket,
    primary,
    readable,
    writable,
    receivedChannel,
    sentChannel,
    requireHandshakeAcceptance = false,
  }) {
    this.request = request;
    this.response = response;
    this.socket = socket;
    this.primary = primary;
    this.readable = readable;
    this.writable = writable;
    this.receivedChannel = receivedChannel;
    this.sentChannel = sentChannel;
    this.requireHandshakeAcceptance = requireHandshakeAcceptance;
    this.handshakeAccepted = !requireHandshakeAcceptance;
    this.pendingReceivedBuffer = requireHandshakeAcceptance ?
      new BoundedSlabBuffer(kMaxPendingServerInboundBytes) :
      null;
    this.cleanupTargets = [];
    this.closed = false;
    this.observingEnd = false;
    this.inWriteOrEnd = 0;
    this.deferredCleanup = false;
    this.sentQueue = [];
    this.drainingSent = false;
    this.cleanupBound = this.cleanup.bind(this);
    this.originalPush = null;
    this.wrappedPush = null;
    this.originalWrite = null;
    this.wrappedWrite = null;
    this.originalEnd = null;
    this.wrappedEnd = null;

    if (receivedChannel !== undefined) {
      this.receivedParser = new WebSocketFrameParser(
        (frame) => {
          if (this.receivedChannel.hasSubscribers) {
            this.receivedChannel.publish({
              request: this.request,
              response: this.response,
              socket: this.socket,
              ...frame,
            });
          }
        },
        kDefaultMaxObservedFrameBytes,
        (skipped) => recordSkippedDataFrame(this.request, 'received', skipped),
      );
    }

    if (sentChannel !== undefined || requireHandshakeAcceptance) {
      if (sentChannel !== undefined) {
        this.sentParser = new WebSocketFrameParser(
          (frame) => {
            if (this.sentChannel.hasSubscribers) {
              this.sentChannel.publish({
                request: this.request,
                response: this.response,
                socket: this.socket,
                ...frame,
              });
            }
          },
          kDefaultMaxObservedFrameBytes,
          (skipped) => recordSkippedDataFrame(this.request, 'sent', skipped),
        );
      }
      if (requireHandshakeAcceptance) {
        this.sentPreludeSkipper = new HttpUpgradePreludeSkipper({
          onAccepted: () => this.onServerHandshakeAccepted(),
          onRejected: () => this.cleanup(),
        });
      }
    }
  }

  hasActiveSubscribers() {
    const canReceive = this.receivedParser !== undefined &&
      !this.receivedParser.failed &&
      Boolean(this.receivedChannel?.hasSubscribers);
    const canSend = this.sentParser !== undefined &&
      !this.sentParser.failed &&
      Boolean(this.sentChannel?.hasSubscribers);
    return canReceive || canSend;
  }

  onServerHandshakeAccepted() {
    this.handshakeAccepted = true;
    const pending = this.pendingReceivedBuffer;
    this.pendingReceivedBuffer = null;

    if (pending === null) {
      return;
    }

    if (pending.overflow) {
      this.receivedParser?.fail();
      return;
    }

    if (this.receivedParser === undefined || !this.receivedChannel?.hasSubscribers) {
      pending.clear();
      return;
    }

    const bytes = pending.toBuffer();
    pending.clear();
    if (bytes.byteLength > 0) {
      this.receivedParser.execute(bytes);
    }
  }

  enable(head) {
    if (this.receivedParser !== undefined && this.readable?.push) {
      this.originalPush = this.readable.push;
      const observer = this;
      function push(chunk, encoding) {
        observer.observeReceivedChunk(chunk, encoding);
        return ReflectApply(observer.originalPush, this, arguments);
      }
      this.wrappedPush = push;
      this.readable.push = push;
    }

    const needsWriteHook = (this.sentParser !== undefined || this.sentPreludeSkipper !== undefined) &&
      this.writable?.write;

    if (needsWriteHook) {
      this.originalWrite = this.writable.write;
      const observer = this;
      function write(chunk, encoding, callback) {
        if (observer.observingEnd) {
          return ReflectApply(observer.originalWrite, this, arguments);
        }
        const canObserve = !this.destroyed && !this.writableEnded;
        const defaultEncoding = this._writableState?.defaultEncoding;
        const buffer = canObserve ? toBuffer(chunk, encoding, defaultEncoding) : null;
        observer.inWriteOrEnd++;
        try {
          const result = ReflectApply(observer.originalWrite, this, arguments);
          if (buffer !== null && !observer.closed) {
            observer.enqueueSentBuffer(buffer);
          }
          return result;
        } finally {
          observer.inWriteOrEnd--;
          if (observer.inWriteOrEnd === 0 && observer.deferredCleanup) {
            observer.deferredCleanup = false;
            observer.cleanup();
          }
        }
      }
      this.wrappedWrite = write;
      this.writable.write = write;

      if (typeof this.writable.end === 'function') {
        this.originalEnd = this.writable.end;
        function end(chunk, encoding, callback) {
          const canObserve = typeof chunk !== 'function' && !this.destroyed && !this.writableEnded;
          const defaultEncoding = this._writableState?.defaultEncoding;
          const buffer = canObserve ? toBuffer(chunk, encoding, defaultEncoding) : null;
          const wasObservingEnd = observer.observingEnd;
          observer.observingEnd = true;
          observer.inWriteOrEnd++;
          try {
            const result = ReflectApply(observer.originalEnd, this, arguments);
            if (buffer !== null && !observer.closed) {
              observer.enqueueSentBuffer(buffer);
            }
            return result;
          } finally {
            observer.observingEnd = wasObservingEnd;
            observer.inWriteOrEnd--;
            if (observer.inWriteOrEnd === 0 && observer.deferredCleanup) {
              observer.deferredCleanup = false;
              observer.cleanup();
            }
          }
        }
        this.wrappedEnd = end;
        this.writable.end = end;
      }
    }

    this.addCleanupTarget(this.primary);
    this.addCleanupTarget(this.readable);
    this.addCleanupTarget(this.writable);
    this.addCleanupTarget(this.socket);

    if (this.receivedParser !== undefined && head?.byteLength > 0) {
      this.observeReceivedBuffer(head);
    }
  }

  addCleanupTarget(target) {
    if (target == null ||
        typeof target.once !== 'function' ||
        this.cleanupTargets.includes(target)) {
      return;
    }

    this.cleanupTargets.push(target);
    target.once('close', this.cleanupBound);
    // Use errorMonitor so cleanup never suppresses unhandled 'error' throws.
    target.once(errorMonitor, this.cleanupBound);
  }

  observeReceivedChunk(chunk, encoding) {
    if (this.closed) {
      return;
    }
    if (!this.receivedChannel?.hasSubscribers) {
      this.receivedParser?.fail();
      if (!this.hasActiveSubscribers()) {
        this.cleanup();
      }
      return;
    }
    if (this.receivedParser.failed) {
      return;
    }
    const buffer = toBuffer(chunk, encoding);
    if (buffer !== null) {
      this.observeReceivedBuffer(buffer);
    }
  }

  observeReceivedBuffer(buffer) {
    if (!this.handshakeAccepted) {
      this.pendingReceivedBuffer?.append(buffer);
      return;
    }
    this.receivedParser.execute(buffer);
  }

  enqueueSentBuffer(buffer) {
    if (this.closed) {
      return;
    }
    if (this.drainingSent) {
      // Preserve exact stream write order when a subscriber writes re-entrantly
      // from inside a multi-frame write callback.
      this.sentQueue.push(Buffer.from(buffer));
      return;
    }

    this.drainingSent = true;
    try {
      this.observeSentBuffer(buffer);
      while (this.sentQueue.length > 0 && !this.closed) {
        const next = this.sentQueue.shift();
        this.observeSentBuffer(next);
      }
    } finally {
      this.drainingSent = false;
      this.sentQueue = [];
    }
  }

  observeSentBuffer(buffer) {
    if (this.closed) {
      return;
    }

    if (this.sentPreludeSkipper !== undefined && !this.sentPreludeSkipper.done) {
      if (!this.hasActiveSubscribers()) {
        this.cleanup();
        return;
      }
      this.sentPreludeSkipper.execute(buffer, (remainder) => {
        if (this.sentParser !== undefined && this.sentChannel?.hasSubscribers) {
          this.sentParser.execute(remainder);
        } else if (this.sentParser !== undefined) {
          this.sentParser.fail();
        }
      });
      return;
    }

    if (!this.sentChannel?.hasSubscribers) {
      this.sentParser?.fail();
      if (!this.hasActiveSubscribers()) {
        this.cleanup();
      }
      return;
    }

    this.sentParser?.execute(buffer);
  }

  cleanup() {
    if (this.inWriteOrEnd > 0) {
      this.deferredCleanup = true;
      return;
    }

    if (this.closed) {
      return;
    }

    this.closed = true;

    for (let i = 0; i < this.cleanupTargets.length; i++) {
      const target = this.cleanupTargets[i];
      target.removeListener('close', this.cleanupBound);
      target.removeListener(errorMonitor, this.cleanupBound);
    }

    if (this.originalPush !== null && this.readable.push === this.wrappedPush) {
      this.readable.push = this.originalPush;
    }

    if (this.originalWrite !== null && this.writable.write === this.wrappedWrite) {
      this.writable.write = this.originalWrite;
    }

    if (this.originalEnd !== null && this.writable.end === this.wrappedEnd) {
      this.writable.end = this.originalEnd;
    }

    this.receivedParser?.reset();
    this.sentParser?.reset();
    this.sentPreludeSkipper?.reset();
    this.pendingReceivedBuffer?.clear();
    this.pendingReceivedBuffer = null;
    this.sentQueue = [];

    this.primary[kObserverState] = undefined;
  }
}

function observeClientWebSocketUpgrade(request, response, socket, head) {
  if (!onClientRequestUpgradeChannel.hasSubscribers &&
      !onClientFrameReceivedChannel.hasSubscribers &&
      !onClientFrameSentChannel.hasSubscribers) {
    return;
  }

  if (!isObservableClientWebSocketUpgrade(response)) {
    return;
  }

  if (onClientRequestUpgradeChannel.hasSubscribers) {
    onClientRequestUpgradeChannel.publish({
      request,
      response,
      socket,
      head,
      protocol: 'websocket',
    });
  }

  const observeReceived = onClientFrameReceivedChannel.hasSubscribers;
  const observeSent = onClientFrameSentChannel.hasSubscribers;

  if (!observeReceived && !observeSent) {
    return;
  }

  if (socket[kObserverState] !== undefined) {
    return;
  }

  const observer = new WebSocketObserver({
    request,
    response,
    socket,
    primary: socket,
    readable: socket,
    writable: socket,
    receivedChannel: observeReceived ? onClientFrameReceivedChannel : undefined,
    sentChannel: observeSent ? onClientFrameSentChannel : undefined,
  });
  socket[kObserverState] = observer;
  observer.enable(head);
}

function observeServerWebSocketUpgrade(request, socketOrStream, socket, head, parseHead = true) {
  if (!onServerRequestUpgradeChannel.hasSubscribers &&
      !onServerFrameReceivedChannel.hasSubscribers &&
      !onServerFrameSentChannel.hasSubscribers) {
    return;
  }

  if (!hasWebSocketHeader(request.headers?.upgrade)) {
    return;
  }

  if (onServerRequestUpgradeChannel.hasSubscribers) {
    onServerRequestUpgradeChannel.publish({
      request,
      socketOrStream,
      head,
      protocol: 'websocket',
    });
  }

  const observeReceived = onServerFrameReceivedChannel.hasSubscribers;
  const observeSent = onServerFrameSentChannel.hasSubscribers;

  if (!observeReceived && !observeSent) {
    return;
  }

  if (socketOrStream[kObserverState] !== undefined) {
    return;
  }

  const observer = new WebSocketObserver({
    request,
    socket,
    primary: socketOrStream,
    readable: socketOrStream,
    writable: socketOrStream,
    receivedChannel: observeReceived ? onServerFrameReceivedChannel : undefined,
    sentChannel: observeSent ? onServerFrameSentChannel : undefined,
    requireHandshakeAcceptance: true,
  });
  socketOrStream[kObserverState] = observer;
  observer.enable(parseHead ? head : undefined);
}

module.exports = {
  hasWebSocketHeader,
  kWebSocketSkippedSeq,
  observeClientWebSocketUpgrade,
  observeServerWebSocketUpgrade,
};
