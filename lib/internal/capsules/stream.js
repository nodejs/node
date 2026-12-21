'use strict';

const {
  ArrayPrototypeFilter,
  ArrayPrototypeMap,
  ArrayPrototypePush,
  ArrayPrototypeReduce,
  ArrayPrototypeShift,
  ArrayPrototypeUnshift,
  BigInt,
  FunctionPrototypeBind,
  Number,
  NumberParseInt,
  PromiseWithResolvers,
  SymbolAsyncIterator,
  TypedArrayPrototypeGetBuffer,
  TypedArrayPrototypeGetByteLength,
  TypedArrayPrototypeGetByteOffset,
  TypedArrayPrototypeSet,
  Uint8Array,
} = primordials;

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_STATE,
  },
} = require('internal/errors');

const {
  getWriter,
  validateFunction,
  validateObject,
  validateInteger,
  validateString,
} = require('internal/validators');

const { setTimeout } = require('timers');
let debug = require('internal/util/debuglog').debuglog('capsule', (fn) => {
  debug = fn;
});

const { FlowController } = require('internal/capsules/quicheport/flowcontroller');
const { WebTransportCapsules } = require('internal/capsules/parser/webtransportcapsules');
const { kSetStreamId } = require('internal/capsules/symbols');

// === SHARED CAPSULE CODE ===

/**
 * WebTransport stream events
 * @typedef {import('./session.js').CapsuleWebTransportSession} CapsuleWebTransportSession
 * @typedef {import('./session.js').StreamControlable} StreamControlable
 * @typedef {import('./parser/parserbase.js').ParserBase} ParserBase
 * @typedef {import('./quicheport/flowcontroller.js').FlowControlable} FlowControlable
 * @typedef {import('./quicheport/streamidmanager.js').StreamIdManager} StreamIdManager
 */

/**
 * @typedef {object} MinimalStreamWriter
 * @property {(chunk: *) => boolean} writeSync Synchronously writes a chunk, returning whether the buffer accepts more.
 * @property {(arg0: { errorcode: number }) => *} fail Fails the writer with the given error code.
 * @property {() => number} endSync Synchronously ends the writer and returns the byte count.
 * @property {() => number} end - to have it compatible, endSync never fails
 */

/**
 * Native NativeWebTransportStream
 * matches node.js QuicStream in properties
 * @typedef {object} NativeWebTransportStream
 * @property {StreamWriter | MinimalStreamWriter} writer The underlying stream writer.
 * @property {'bidi' | 'uni'} direction The stream directionality.
 * @property {boolean} pending Whether the stream is still pending.
 * @property {Promise<void>} opened Resolves when the stream is opened.
 * @property {bigint=} sendGroupId The send group ID of the stream.
 * @property {number=} sendOrder The send order of the stream.
 * @property {bigint=} id The stream ID.
 * @property {(args: { sendOrder: number, sendGroupId: bigint }) => void} updateSendOrderAndGroup
 *   Updates the send order and group.
 * @property {(code: number) => void} stopSending Requests the peer to stop sending.
 * @property {(code: number) => void} resetStream Resets the stream with a code.
 * @property {OnStreamErrorCallback} onreset Callback for a stream reset.
 * @property {OnStreamErrorCallback} onstopsending Callback for a stop sending signal.
 * @property {((this: NativeWebTransportStream, sessionid: bigint | null) => void)=} onsessionid
 *   Callback for the determined session id.
 * @property {((this: NativeWebTransportStream, headers: object) => void)=} onheaders Callback for incoming headers.
 * @property {(option?: { reason?: string, code?: number }) => void} destroy Destroys the stream.
 * @property {{ bytesReceived: bigint, bytesSent: bigint, maxOffsetAcknowledged?: bigint }=} stats
 *   The stream statistics.
 */

/**
 * @typedef {object} ReadDataInt
 * @property {Uint8Array=} data The data chunk.
 * @property {boolean} fin Whether this is the final chunk.
 */

/**
 * @callback OnStreamErrorCallback
 * @this {NativeWebTransportStream}
 * @param {*} error
 * @returns {void}
 */

/**
 * @typedef {object} StreamWriter
 * @property {(chunk: *) => boolean} writeSync Synchronously writes a chunk, returning whether the buffer accepts more.
 * @property {(arg0: { errorcode: number }) => *} fail Fails the writer with the given error code.
 * @property {(chunk: Uint8Array[] | Uint8Array | string, options?: { signal?: AbortSignal }) => Promise<void>} write
 *   Writes a chunk asynchronously.
 * @property {(options?: { signal?: AbortSignal }) => Promise<number>} end Ends the writable side asynchronously.
 * @property {() => number} endSync Synchronously ends the writable side and returns the byte count.
 */

/**
 * @typedef {object} CapsuleStreamHandler
 * @property {() => void} drainWrites - Flushes pending writes.
 * @property {(params: { data: Uint8Array[] | undefined; fin: boolean }) => void} recvData - Receives data.
 * @property {(offset: bigint) => boolean | undefined} updateSendWindowOffset - Updates the send window offset.
 * @property {() => void} onFin - Handles the FIN signal reception.
 * @property {(type: 'resetStream' | 'stopSending', code: number, reliableSize?: bigint) => void} onStreamSignal
 *   - Handles incoming stream signals like resets or stops.
 * @property {(sessionid: bigint|null) => void} receiveSessionId - Receives the determined session id.
 */

/**
 * Called when session id (e.g. for Webtransport streams) is determined
 * @callback OnSessionIdCallback
 * @this {NativeWebTransportStream}
 * @param {bigint|null|undefined} sessionid Id of the session stream or undefined
 *   if no session stream is determined.
 * @returns {void}
 */

let processnextTick = (/** @type {{ (): void;  }} */ func) =>
  setTimeout(func, 0);
// @ts-ignore
if (typeof process !== 'undefined') processnextTick = process.nextTick;

/**
 * @param {{ readerWait: PromiseWithResolvers<void>|undefined; readerWaitTimeOut: boolean; }} inner
 */
function handleReaderWake(inner) {
  const wait = inner.readerWait;
  inner.readerWait = undefined;
  inner.readerWaitTimeOut = false;
  wait?.resolve();
}

class CapsuleWebTransportStream {
  #inner = {
    __proto__: null,
    /** @type {bigint | undefined} */
    streamid: undefined,
    /** @type {ParserBase | undefined} */
    capsuleParser: undefined,
    /** @type {WebTransportCapsules | undefined} */
    wtCapsules: undefined,
    /**  @type {FlowController | undefined} */
    flowController: undefined,
    /**  @type {StreamIdManager | undefined} */
    streamIdManager: undefined,
    /**  @type {FlowController | undefined} */
    sessionFlowController: undefined,
    /**  @type {StreamControlable | undefined} */
    sessionControl: undefined,
    /**  @type {FlowControlable| undefined} */
    flowControlable: undefined,
    /** @type {StreamWriter|undefined} */
    writer: undefined,
    /** @type {CapsuleStreamHandler|undefined} */
    parserTarget: undefined,
    /** @type {Array<ReadDataInt>} */
    incomdata: [],
    /** @type {Array<{buf?:Uint8Array,fin:boolean}>} */
    outgochunks: [],
    /** @type {PromiseWithResolvers<void>|undefined} */
    readerWait: undefined,
    /** @type {boolean} */
    readerWaitTimeOut: false,
    /** @type {PromiseWithResolvers<void>} */
    openedProm: PromiseWithResolvers(),
    final: false,
    finalmessagesend: false,
    iteratorLocked: false,
    stopReading: true,
    drainReads: false,
    recvBytes: 0,
    outgoingClosed: false,
    incomingClosed: false,
    closed: false,
    unidirectional: false,
    incoming: false,
    /** @type {bigint|undefined} */
    sendGroupId: undefined,
    /** @type {number|undefined} */
    sendOrder: undefined,
    /** @type {NativeWebTransportStream["stats"] | undefined} */
    stats: undefined,
    /* callbacks */
    /** @type {OnStreamErrorCallback | undefined} */
    onreset: undefined,
    /** @type {OnSessionIdCallback | undefined} */
    onsessionid: undefined,
    /** @type {OnStreamErrorCallback | undefined} */
    onstopsending: undefined,
    /** @type {((arg: {errorCode: number} | undefined) => void) | undefined} */
    writerOnStopSending: undefined,
    /** @type {(() => void)|undefined} */
    drainWrites: undefined,
  };
  /**
   * @param {{streamid?: bigint,
   * unidirectional: boolean,
   * incoming: boolean,
   * budget: number | undefined,
   * capsuleParser: ParserBase
   * wtCapsules: WebTransportCapsules
   * sessionControl: StreamControlable
   * sessionFlowController: FlowController,
   * streamIdManager: StreamIdManager,
   * sendGroupId: bigint,
   * sendOrder: number,
   * }} args
   */
  constructor({
    streamid,
    unidirectional,

    budget,
    incoming,
    capsuleParser,
    wtCapsules,
    sessionControl,
    sessionFlowController,
    streamIdManager,
    sendGroupId,
    sendOrder,
  }) {
    const inner = this.#inner;
    inner.streamid = streamid;
    inner.capsuleParser = capsuleParser;
    inner.wtCapsules = wtCapsules;
    if (typeof streamid !== 'undefined') {
      wtCapsules.setParserTarget(streamid, this.#parserTarget);
    }
    inner.sessionControl = sessionControl;
    if (typeof sessionControl === 'undefined') {
      throw new ERR_INVALID_STATE('No sessionControl, you crazy person');
    }
    inner.unidirectional = unidirectional;
    inner.incoming = incoming;

    inner.flowController = new FlowController({
      tocontrol: this.#flowControlable,
      sendWindowOffset: unidirectional ?
        wtCapsules.initialStreamSendWindowOffsetUnidi :
        wtCapsules.initialStreamSendWindowOffsetBidi,
      receiveWindowOffset: wtCapsules.initialStreamReceiveWindowOffset,
      shouldAutoTuneReceiveWindow: wtCapsules.streamShouldAutoTuneReceiveWindow,
      receiveWindowSizeLimit: wtCapsules.streamReceiveWindowSizeLimit,
      sessionFlowController,
    });
    // inner.budget = budget
    inner.sessionFlowController = sessionFlowController;
    inner.streamIdManager = streamIdManager;
    inner.sendGroupId = sendGroupId;
    inner.sendOrder = sendOrder;

    if (unidirectional) {
      if (incoming) {
        inner.outgoingClosed = true;
      } else {
        inner.incomingClosed = true;
      }
    }

    if (typeof streamid !== 'undefined') {
      this.#maySendInitialParameters();
      inner.openedProm.resolve();
    }
  }
  /**
   *
   * @param {bigint} streamid
   */
  [kSetStreamId](streamid) {
    const inner = this.#inner;
    if (typeof inner.streamid !== 'undefined')
      throw new ERR_INVALID_STATE('Streamid is already set');
    inner.streamid = streamid;
    inner.wtCapsules?.setParserTarget(streamid, this.#parserTarget);
    this.#maySendInitialParameters();
    inner.openedProm.resolve();
  }

  #maySendInitialParameters() {
    const inner = this.#inner;
    // Note inside node.js this should be dropped
    let skip = false; // Skips the initial parameters at environment with settings
    if (typeof process !== 'undefined') {
      if (process.version) {
        const majorVersion = NumberParseInt(
          process.version.split('.')[0].substring(1),
        );
        if (majorVersion >= 20) skip = true;
      }
    }
    if (!skip || inner.capsuleParser?.initialParametersMandatory()) {
      inner.flowController?.sendWindowUpdate();
    }
  }

  get #parserTarget() {
    const inner = this.#inner;
    if (inner.parserTarget) return inner.parserTarget;

    const stream = this;

    function processRead() {
      if (inner.readerWait && !inner.readerWaitTimeOut) {
        inner.readerWaitTimeOut = true;
        setTimeout(handleReaderWake, 0, inner);
      }
    }

    /**
     *
     * @param {bigint|null} sessionid
     */
    function receiveSessionId(sessionid) {
      inner.onsessionid?.call(stream, sessionid);
    }

    /**
     * @param {object} obj
     * @param {Uint8Array[]|undefined} obj.data
     * @param {boolean} obj.fin
     */
    function recvData({ data, fin }) {
      let datasize = 0;
      if (data) {
        const newincomdata = ArrayPrototypeMap(
          data,
          (
            /** @type {Uint8Array|undefined} */ el,
            /** @type {number} */ ind,
            /** @type {Uint8Array[]} */ array,
          ) => ({
            data: el,
            fin: fin && ind + 1 === array.length,
          }),
        );
        datasize = ArrayPrototypeReduce(
          data,
          (/** @type {number} */ acc, /** @type {Uint8Array} */ curVal) =>
            acc + TypedArrayPrototypeGetByteLength(curVal),
          0,
        );
        ArrayPrototypePush(inner.incomdata, ...newincomdata);
      } else if (fin) {
        ArrayPrototypePush(inner.incomdata, { data: undefined, fin });
      }
      if (datasize > 0) {
        const checkstream =
          inner.flowController?.updateHighestReceivedOffset(datasize);
        const checksession =
          inner.sessionFlowController?.updateHighestReceivedOffset(datasize);
        if (checksession && checkstream) {
          // As the highest received offset has changed, check to see if this is a
          // violation of flow control.

          if (
            inner.flowController?.flowControlViolation() ||
            inner.sessionFlowController?.flowControlViolation()
          ) {
            stream.#flowControlable.closeConnection({
              code: 63 /* QUIC_FLOW_CONTROL_SENT_TOO_MUCH_DATA */,
              reason: 'Flow control violation after increasing offset',
            });

            return;
          }
        }
      }
      if (inner.incomdata.length > 0) {
        if (!inner.stopReading) processRead();
      }
    }

    function drainWrites() {
      let finsend = false;
      if (
        !inner.capsuleParser ||
        !inner.flowController ||
        !inner.sessionFlowController ||
        typeof inner.streamid === 'undefined'
      )
        return;

      /**
       * @type {Uint8Array<ArrayBufferLike>[]}
       */
      const capsuleChunks = [];
      let fin = false;
      let windowSize;
      let bytesToSend = 0n;
      if (
        inner.flowController.sendWindowSize() <
        inner.sessionFlowController.sendWindowSize()
      ) {
        windowSize = inner.flowController.sendWindowSize();
      } else {
        windowSize = inner.sessionFlowController.sendWindowSize();
      }
      let outgoChunkSend = true;
      while (
        inner.outgochunks.length > 0 &&
        (!inner.capsuleParser?.blocked ||
          inner.final ||
          !inner.wtCapsules?.shouldYieldStream(inner.streamid)) &&
        windowSize > 0n
      ) {
        const cur = ArrayPrototypeShift(inner.outgochunks);
        if (cur) {
          const payload = cur.buf;
          if (typeof payload !== 'undefined') {
            let payl = payload;
            if (TypedArrayPrototypeGetByteLength(payl) === 0 && !cur.fin) {
              throw new ERR_INVALID_STATE(
                'Trying to send zero length capsule without a fin',
              );
            }
            if (BigInt(TypedArrayPrototypeGetByteLength(payl)) > windowSize) {
              const len = Number(windowSize);
              // ok we have to split
              {
                const src = new Uint8Array(
                  TypedArrayPrototypeGetBuffer(payl),
                  TypedArrayPrototypeGetByteOffset(payl) + len,
                  TypedArrayPrototypeGetByteLength(payl) - len,
                );
                const dest = new Uint8Array(payload.byteLength - len);
                TypedArrayPrototypeSet(dest, src);
                ArrayPrototypeUnshift(inner.outgochunks, {
                  fin: cur.fin,
                  buf: dest,
                });
                outgoChunkSend = false; // Remaing part is send later
              }
              cur.fin = false;
              cur.buf = payl = new Uint8Array(
                payload.buffer,
                payload.byteOffset,
                len,
              );
            }
            const plength = BigInt(payl.byteLength);
            windowSize -= plength;
            bytesToSend += plength;
            ArrayPrototypePush(capsuleChunks, payl);
          }
          fin ||= !!cur?.fin;
        }
      }

      if (fin || bytesToSend > 0n) {
        inner.capsuleParser.writeCapsule({
          type: fin ?
            WebTransportCapsules.WT_STREAM_WFIN :
            WebTransportCapsules.WT_STREAM_WOFIN,
          headerVints: [inner.streamid],
          payload: bytesToSend > 0n ? capsuleChunks : undefined,
        });
      }
      finsend ||= fin;

      if (bytesToSend > 0n) {
        inner.flowController.addBytesSent(bytesToSend);
        inner.sessionFlowController.addBytesSent(bytesToSend);
      }
      if (outgoChunkSend) {
        inner.drainWrites?.();
      }

      if (finsend) {
        stream.#closeOutgoing();
        return;
      }

      if (
        inner.capsuleParser.blocked &&
        !inner.final &&
        inner.wtCapsules?.shouldYieldStream(inner.streamid) &&
        inner.outgochunks.length > 0
      ) {
        inner.wtCapsules.scheduleDrainWriteStream(inner.streamid);
      }
      /*
    if (
      inner.final &&
      inner.outgochunks.length === 0 &&
      !inner.finalmessagesend
    ) {
      processnextTick(() => {
        inner.jsobj?.onStreamNetworkFinish({
          nettask: 'streamFinal'
        })
      })
      this.finalmessagesend = true
    }
    */
    }

    /**
     * @param {bigint} offset
     * @returns {boolean|undefined}
     */
    function updateSendWindowOffset(offset) {
      return inner.flowController?.updateSendWindowOffset(offset);
    }

    /**
     * @param {'resetStream'|'stopSending'} type
     * @param {number} code
     * @param {bigint|undefined} reliableSize
     */

    function onStreamSignal(type, code, reliableSize) {
      // FIXME check for error in reliableSize
      switch (type) {
        case 'resetStream':
          stream.#closeIncoming(code);
          break;
        case 'stopSending':
          stream.#closeOutgoing(code);
          break;
      }
    }

    function onFin() {
      stream.#closeIncoming();
    }

    return (inner.parserTarget = {
      drainWrites,
      recvData,
      receiveSessionId,
      updateSendWindowOffset,
      onFin,
      onStreamSignal,
    });
  }

  /**
   * @param {number} [code]
   */
  #closeIncoming(code) {
    const inner = this.#inner;
    inner.incomingClosed = true;
    if (inner.outgoingClosed) this.#onClose();

    const stream = this;
    if (typeof code !== 'undefined')
      processnextTick(() => {
        if (inner.writerOnStopSending)
          inner.writerOnStopSending({ errorCode: code });
        inner.onstopsending?.call(stream, code);
      });
  }

  /**
   * @param {number} [code]
   */
  #closeOutgoing(code) {
    const inner = this.#inner;
    inner.outgoingClosed = true;
    if (inner.incomingClosed) this.#onClose();

    const stream = this;
    if (typeof code !== 'undefined')
      processnextTick(() => {
        // if ( inner.writerOnStopSending)
        //  inner.readerOnReset({ errorCode: code })
        inner.onreset?.call(stream, code);
      });
  }

  #onClose() {
    const inner = this.#inner;
    if (inner.closed) return;
    // Ok, inform our session id manager
    if (typeof inner.streamid !== 'undefined') {
      inner.streamIdManager?.onStreamClosed(inner.streamid);
      // Also remove from capsule parser
      inner.wtCapsules?.removeStream(inner.streamid);
    }
    inner.closed = true;
  }

  /**
   *
   * @param {object} [options]
   * @param {number} [options.code]
   * @param {string} [options.reason]
   */
  destroy(options) {
    if (this.#inner.closed) return;
    validateObject(options, 'options');
    const { reason, code } = options ?? {};
    if (reason !== undefined) {
      validateString(reason, 'options.reason');
    }
    if (code !== undefined) {
      validateInteger(code, 'options.code');
    }
    this.#closeIncoming(code);
    this.#closeOutgoing(code);
  }

  /**
   * Tells the peer to stop sending data for this stream. The optional error
   * code will be sent to the peer as part of the request. If the stream is
   * already destroyed, this is a no-op. No acknowledgement of this action
   * will be provided.
   * @param {number|bigint} code
   */
  stopSending(code = 0n) {
    const inner = this.#inner;
    if (inner.closed) return;
    inner.stopReading = true;
    const abortCode = Number(code);
    validateInteger(abortCode, 'code');
    if (typeof inner.streamid !== 'undefined')
      inner.capsuleParser?.writeCapsule({
        type: WebTransportCapsules.WT_STOP_SENDING,
        headerVints: [inner.streamid, abortCode],
        payload: undefined,
      });
  }

  /**
   * Tells the peer that this end will not send any more data on this stream.
   * The optional error code will be sent to the peer as part of the
   * request. If the stream is already destroyed, this is a no-op. No
   * acknowledgement of this action will be provided.
   * @param {number|bigint} code
   */
  resetStream(code = 0n) {
    const inner = this.#inner;
    if (inner.closed) return;
    this.#closeOutgoing();
    const resetCode = Number(code);
    validateInteger(resetCode, 'code');
    const reliableSize = inner.flowController?.bytesSent;
    if (typeof inner.streamid !== 'undefined')
      inner.capsuleParser?.writeCapsule({
        type: WebTransportCapsules.WT_RESET_STREAM,
        headerVints: [inner.streamid, Number(code), reliableSize ?? 0n],
        payload: undefined,
      });
  }

  /**
   * Updates the sendOrder and sendGroupId, this is a property
   * currently specific to the capsule parser.
   * @param {{sendOrder: number, sendGroupId: bigint}} options
   */
  updateSendOrderAndGroup(options) {
    const { sendOrder, sendGroupId } = options;
    validateInteger(sendOrder, 'options.sendOrder');
    if (typeof sendGroupId !== 'bigint')
      throw new ERR_INVALID_ARG_TYPE('sendGroupId', ['bigint'], sendGroupId);

    const inner = this.#inner;
    if (!inner.wtCapsules || typeof inner.streamid === 'undefined') return;
    inner.wtCapsules.streamUpdateSendOrderAndGroup(inner.streamid, {
      sendOrder,
      sendGroupId,
    });
  }

  get #flowControlable() {
    const inner = this.#inner;
    if (inner.flowControlable !== undefined) return inner.flowControlable;

    /**
     * @param {bigint} windowOffset
     */
    function sendWindowUpdate(windowOffset) {
      if (!inner.capsuleParser || typeof inner.streamid === 'undefined') return;
      debug('sendwindow offset stream:', windowOffset);
      inner.capsuleParser.writeCapsule({
        type: WebTransportCapsules.WT_MAX_STREAM_DATA,
        headerVints: [inner.streamid, windowOffset],
        payload: undefined,
      });
    }

    /**
     * @param {bigint} windowOffset
     */
    function sendBlocked(windowOffset) {
      if (!inner.capsuleParser || typeof inner.streamid === 'undefined') return;
      inner.capsuleParser.writeCapsule({
        type: WebTransportCapsules.WT_STREAM_DATA_BLOCKED,
        headerVints: [inner.streamid, windowOffset],
        payload: undefined,
      });
    }

    function connected() {
      return inner.sessionControl?.connected ?? false;
    }

    /**
     * @param {{ code: number, reason: string }} arg
     */
    function closeConnection({ code, reason }) {
      if (inner.sessionControl)
        inner.sessionControl.closeConnection({ code, reason });
    }

    function smoothedRtt() {
      if (inner.sessionControl) return Number(inner.sessionControl.smoothedRtt);
      return 333;
    }

    const flowControlable = {
      __proto__: null,
      sendWindowUpdate,
      sendBlocked,
      connected,
      closeConnection,
      smoothedRtt,
    };

    return (inner.flowControlable = flowControlable);
  }

  // Copied from node.js and modified
  /**
   * Returns a Writer for pushing data to this stream incrementally.
   * Non-writable streams return an already-closed Writer.
   * @type {StreamWriter}
   */
  get writer() {
    const inner = this.#inner;
    if (inner.writer !== undefined) return inner.writer;

    const stream = this;

    /**
     * @param {(() => void)} fn
     */
    function setDrainCallback(fn) {
      inner.drainWrites = fn;
    }

    /**
     * @param {((arg: { errorCode: number; } | undefined) => void) | undefined} fn
     */
    function setStopSendingCallback(fn) {
      inner.writerOnStopSending = fn;
    }

    function writeEnded() {
      return inner.final;
    }

    function writeDesiredSize() {
      const ochunksize = inner.outgochunks.reduce(
        (accu, el) => accu + (el?.buf?.byteLength || 0),
        0,
      );
      const streamSize = Number(inner.flowController?.sendWindowSize() ?? 0);
      const sessSize = Number(
        inner.sessionFlowController?.sendWindowSize() ?? 0,
      );
      if (streamSize < sessSize) {
        return streamSize - ochunksize;
      }
      return sessSize - ochunksize;
    }

    /**
     * @param {Uint8Array<ArrayBufferLike>[]} chunks
     * @returns {boolean|undefined}
     */
    function writeChunks(chunks) {
      const outgochunks = ArrayPrototypeMap(
        chunks,
        (/** @type {Uint8Array} */ buf) => ({
          buf,
          fin: false,
        }),
      );
      ArrayPrototypePush(inner.outgochunks, ...outgochunks);
      if (!inner.wtCapsules || typeof inner.streamid === 'undefined') return;
      inner.wtCapsules.scheduler.Schedule(inner.streamid);
      inner.wtCapsules.scheduleDrainWrites();
      return true;
    }

    /**
     * @param {{ errorCode: any; } | Error | undefined} error
     */
    function resetStream(error) {
      const code = error && 'errorCode' in error ? error.errorCode : 0;

      stream.#closeOutgoing();
      if (inner.streamid)
        inner.capsuleParser?.writeCapsule({
          type: WebTransportCapsules.WT_RESET_STREAM,
          headerVints: [inner.streamid, code],
          payload: undefined,
        });
      processnextTick(() => inner.onreset?.call(stream, code));
    }

    function endWrite() {
      inner.final = true;
      ArrayPrototypePush(inner.outgochunks, { fin: true });
      if (!inner.wtCapsules || typeof inner.streamid === 'undefined') return;
      inner.wtCapsules.scheduleDrainWriteStream(inner.streamid);
      inner.wtCapsules.scheduleDrainWrites();
    }

    function nonWritableStream() {
      return !inner.capsuleParser || inner.outgoingClosed;
    }

    function initStreamingSource() {
      // No init as far as I know...
    }

    const writer = getWriter({
      setDrainCallback,
      setStopSendingCallback,
      writeDesiredSize,
      writeEnded,
      writeChunks,
      resetStream,
      endWrite,
      nonWritableStream,
      initStreamingSource,
    });
    return (inner.writer = /** @type {StreamWriter} */ (writer));
  }

  // Portions from node.js's QuicStream, see node.js license in backports dir
  /**
   * Returns an AsyncIterator that yields Uint8Array[] batches of
   * incoming data. Only one iterator can be obtained per stream.
   * Non-readable streams return an immediately-finished iterator.
   * @yields {Uint8Array[]}
   */
  async *[SymbolAsyncIterator]() {
    const inner = this.#inner;
    if (inner.iteratorLocked) {
      throw new ERR_INVALID_STATE('Stream is already being read');
    }
    inner.stopReading = false;
    inner.iteratorLocked = true;
    if (
      inner.incomingClosed &&
      ((inner.unidirectional && !inner.incoming) ||
        inner.incomdata.length === 0)
    )
      return; // Probably unidirectional or already closed
    while (
      !inner.stopReading ||
      inner.drainReads ||
      inner.incomdata.length > 0
    ) {
      if (inner.incomdata.length > 0) {
        const deliverData = inner.incomdata;
        inner.incomdata = [];
        let fin = false;
        const data = ArrayPrototypeFilter(
          ArrayPrototypeMap(
            deliverData,
            (
              /** @type {{ fin: boolean; data: Uint8Array|undefined; }} */ el,
            ) => {
              fin ||= el.fin;
              return el.data;
            },
          ),
          (/** @type {Uint8Array|undefined} */ el) =>
            typeof el !== 'undefined' && el.byteLength > 0,
        );
        const datalength = ArrayPrototypeReduce(
          data,
          (
            /** @type {number} */ curval,
            /** @type {Uint8Array|undefined} */ chunk,
          ) =>
            curval +
            ((typeof chunk !== 'undefined' &&
              TypedArrayPrototypeGetByteLength(chunk)) ??
              0),
          0,
        );
        if (datalength > 0) {
          yield data;
          inner.flowController?.addBytesConsumed(datalength || 0);
          inner.sessionFlowController?.addBytesConsumed(datalength || 0);
        }
        if (fin) {
          return;
        }
      }

      if (inner.drainReads) return; // to be verified

      if (inner.incomdata.length === 0) {
        const wait = (inner.readerWait = PromiseWithResolvers());
        // Wait for promise to fulfill
        await wait.promise;
      }
    }
  }

  // Callbacks setter and getters
  /** @type {OnStreamErrorCallback} */
  get onreset() {
    // @ts-ignore
    return this.#inner.onreset;
  }

  set onreset(fn) {
    const inner = this.#inner;
    if (fn === undefined) {
      inner.onreset = undefined;
    } else {
      validateFunction(fn, 'onreset');
      inner.onreset = FunctionPrototypeBind(fn, this);
    }
  }

  /** @type {OnSessionIdCallback} */
  get onsessionid() {
    // @ts-ignore
    return this.#inner.onsessionid;
  }

  set onsessionid(fn) {
    const inner = this.#inner;
    if (fn === undefined) {
      inner.onsessionid = undefined;
    } else {
      validateFunction(fn, 'onsessionid');
      inner.onsessionid = FunctionPrototypeBind(fn, this);
    }
  }

  /** @type {OnStreamErrorCallback} */
  get onstopsending() {
    // @ts-ignore
    return this.#inner.onstopsending;
  }

  set onstopsending(fn) {
    const inner = this.#inner;
    if (fn === undefined) {
      inner.onstopsending = undefined;
    } else {
      validateFunction(fn, 'onstopsending');
      inner.onstopsending = FunctionPrototypeBind(fn, this);
    }
  }

  get direction() {
    return this.#inner.unidirectional ? 'uni' : 'bidi';
  }

  get pending() {
    return typeof this.#inner.streamid === 'undefined';
  }

  get id() {
    return this.#inner.streamid;
  }

  get opened() {
    return this.#inner.openedProm.promise;
  }

  get sendGroupId() {
    return this.#inner.sendGroupId;
  }

  get sendOrder() {
    return this.#inner.sendOrder;
  }

  /** @type {NativeWebTransportStream["stats"]} */
  get stats() {
    const inner = this.#inner;
    if (inner.stats) return inner.stats;

    inner.stats = {
      get bytesReceived() {
        return inner.flowController?.highestReceivedByteOffset ?? 0n;
      },
      get bytesSent() {
        return inner.flowController?.bytesSent ?? 0n;
      },
    };
    return inner.stats;
  }
}

exports.CapsuleWebTransportStream = CapsuleWebTransportStream;
/**
 * @param {ConstructorParameters<typeof CapsuleWebTransportStream>[0]} options
 * @returns {CapsuleWebTransportStream}
 */
exports.createStream = (options) => new CapsuleWebTransportStream(options);
