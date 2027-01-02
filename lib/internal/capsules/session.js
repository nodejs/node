'use strict';

const {
  BigInt,
  FunctionPrototypeBind,
  MathCeil,
  Number,
  NumberParseInt,
  PromiseResolve,
  PromiseWithResolvers,
  TypedArrayPrototypeGetByteLength,
} = primordials;

const {
  codes: {
    ERR_CAPSULE_WEBTRANSPORT_OPEN_STREAM_FAILED, // TODO backport
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
    ERR_INVALID_STATE,
  },
} = require('internal/errors');

const {
  validateBoolean,
  validateFunction,
  validateObject,
  validateOneOf,
  validateInteger,
  validateString,
} = require('internal/validators');

let debug = require('internal/util/debuglog').debuglog('capsule', (fn) => {
  debug = fn;
});

const { WebTransportCapsules } = require('internal/capsules/parser/webtransportcapsules');
const { FlowController } = require('internal/capsules/quicheport/flowcontroller');
const { StreamIdManager } = require('internal/capsules/quicheport/streamidmanager');
const { createStream } = require('internal/capsules/stream');
const { kSetCapsules, kSetStreamId } = require('internal/capsules/symbols');

// === SHARED CAPSULE CODE ===

/**
 * @typedef {import('./parser/parserbase.js').ParserBase} ParserBase
 */

// copied from node.js
const kEmptyObject = { __proto__: null };
const kNilDatagramId = 0n;

/**
 * @typedef {object} NativeWebTransportSessionControl
 * @property {(this: NativeWebTransportSessionControl, error: *) => void} onerror Callback for session errors.
 * @property {(this: NativeWebTransportSessionStreamCreator, datagram: Uint8Array) => void} ondatagram
 *   Callback for incoming datagrams.
 * @property {(this: NativeWebTransportSessionControl, code: number, reason: string | undefined) => void}
 *   onwtsessionclose Callback for incoming close capsules.
 * @property {bigint | null} id The session ID, if determined.
 * @property {Promise<void>} opened Resolves when the session finishes startup.
 * @property {Promise<void>} closed Resolves when the session is closed.
 * @property {(code: number, reason: string | undefined) => void} closeWebtransportSessionStream
 *   Closes the session control stream.
 * @property {(datagram: Uint8Array) => Promise<bigint>} sendDatagram Sends a datagram and resolves with its id.
 */

/**
 * This interfaces matches a subset of QuicSession properties
 * @typedef {object} NativeWebTransportSessionStreamCreator
 * @property {{ bytesReceived: bigint, bytesSent: bigint, minRtt: bigint, rttVar: bigint, smoothedRtt: bigint,
 *   datagramsLost: bigint }} stats The session statistics.
 * @property {{ remoteTransportParams: { maxDatagramFrameSize: bigint },
 *   streamId?: bigint | null,
 *   exportKeyingMaterial?: (length: number, label: string, context?: Uint8Array) =>
 *     Uint8Array | Promise<Uint8Array> | undefined }}
 *   connection The underlying connection.
 * @property {(this: NativeWebTransportSessionStreamCreator, error: *) => void} onerror Callback for session errors.
 * @property {(this: NativeWebTransportSessionStreamCreator) => void} ongoaway Callback for a received GOAWAY frame.
 * @property {(this: NativeWebTransportSessionStreamCreator, stream: NativeWebTransportStream) => void} onstream
 *   Callback for incoming streams.
 * @property {(this: NativeWebTransportSessionStreamCreator, datagram: Uint8Array) => void} ondatagram
 *   Callback for incoming datagrams.
 * @property {(option: { incremental: boolean, waitUntilAvailable: boolean, budget: number, sendGroupId: bigint,
 *   sendOrder: number, webtransportSession: NativeWebTransportSessionControl }) => NativeWebTransportStream}
 *   createBidirectionalStream Creates a new bidirectional stream.
 * @property {(option: { incremental: boolean, waitUntilAvailable: boolean, budget: number, sendGroupId: bigint,
 *   sendOrder: number, webtransportSession: NativeWebTransportSessionControl }) => NativeWebTransportStream}
 *   createUnidirectionalStream Creates a new unidirectional stream.
 * @property {(datagram: Uint8Array) => Promise<bigint>} sendDatagram Sends a datagram and resolves with its id.
 * @property {(option?: { code?: bigint | number, type?: 'transport' | 'application', reason?: string }) => void} close
 *   Closes the session.
 */

/**
 * @typedef {import('./stream.js').NativeWebTransportStream} NativeWebTransportStream
 * @typedef {import('./stream.js').CapsuleWebTransportStream} CapsuleWebTransportStream
 * @typedef {import('./quicheport/flowcontroller.js').FlowControlable} FlowControlable
 */

// next partially copied from node.js, c.f. the applicable license in backports LICENSE.nodejs
// There are throughout the file other portions ported from quic.js
/**
 * Called when the peer sends a GOAWAY frame.
 * @callback OnGoawayCallback
 * @this {NativeWebTransportSessionStreamCreator}
 * @returns {void}
 */

/**
 * @callback OnDatagramCallback
 * @this {NativeWebTransportSessionStreamCreator|NativeWebTransportSessionControl}
 * @param {Uint8Array} datagram
 * @returns {void}
 */

/**
 * Called when session id (e.g. for Webtransport streams) is determined
 * @callback OnWTSessionCloseCallback
 * @this {NativeWebTransportSessionControl}
 * @param {number} code error code from the webtransport session
 * @param {string|undefined} reason error message from the webtransport session
 * @returns {void}
 */

/**
 * Called when a session is destroyed with an error.
 * @callback OnSessionErrorCallback
 * @this {NativeWebTransportSessionControl|NativeWebTransportSessionStreamCreator}
 * @param {any} error
 * @returns {void}
 */

/**
 * @callback OnStreamCallback
 * @this {NativeWebTransportSessionStreamCreator}
 * @param {NativeWebTransportStream} stream
 * @returns {void}
 */

/**
 * @typedef {object} CapsParserControlable
 * @property {() => void} drainWrites Flushes pending writes.
 * @property {(arg: { code: number, reason: string }) => void} closeConnection
 *   Closes the connection with a code and reason.
 * @property {(arg: { code: number, reason: string }) => void} receiveClose Handles an incoming close capsule.
 * @property {(datagram: Uint8Array) => void} receiveDatagram Handles an incoming datagram.
 * @property {(error: any) => void} receiveError Handles an incoming error.
 * @property {() => void} receivedGoaway Handles a received GOAWAY frame.
 * @property {(stream: any) => void} receiveNewStream Handles a newly received stream.
 * @property {bigint} receiveWindowSize The receive window size.
 * @property {StreamIdManager} streamIdMngrUni The stream id manager for unidirectional streams.
 * @property {StreamIdManager} streamIdMngrBi The stream id manager for bidirectional streams.
 * @property {FlowController} flowController The session flow controller.
 * @property {StreamControlable} streamSessionControl Controls the underlying capsule stream.
 * @property {() => void} trySendingUnidirectionalStreams Attempts to open pending unidirectional streams.
 * @property {() => void} trySendingBidirectionalStreams Attempts to open pending bidirectional streams.
 * @property {() => void} [notifyReady] Marks the capsule transport startup complete.
 * @property {boolean} blocked Whether writes are currently blocked.
 */

/**
 * @typedef {object} StreamControlable
 * @property {boolean} connected Whether the underlying stream is (still) established.
 * @property {(arg: { code: number, reason: string }) => void} closeConnection
 *   Closes the connection with a code and reason.
 * @property {bigint} smoothedRtt The smoothed round-trip time estimate.
 */

/**
 * @typedef {object} StreamIdClient
 * @property {() => boolean} canSendMaxStreams Whether another max streams frame may be sent.
 * @property {(maxStreams: bigint, unidirectional: boolean) => void} sendMaxStreams
 *   Sends a max streams frame for the given count.
 */

/**
 * @callback CreateParserFunction
 * @param {CapsuleWebTransportSession} nativesession
 * @param {CapsParserControlable} sessionControlable
 * @returns {ParserBase}
 */

class CapsuleWebTransportSession {
  #inner = {
    __proto__: null,
    /** @type {ParserBase| undefined} */
    capsParser: undefined,
    /** @type {WebTransportCapsules | undefined} */
    wtCapsules: undefined,
    /** @type {CapsParserControlable| undefined} */
    capsParserControlable: undefined,
    /** @type {boolean} */
    isclient: false,
    /** @type {FlowController| undefined} */
    flowController: undefined,
    /** @type {FlowControlable| undefined} */
    flowControlable: undefined,
    /** @type {StreamIdManager| undefined} */
    streamIdMngrUni: undefined,
    /** @type {StreamIdManager| undefined} */
    streamIdMngrBi: undefined,
    /** @type {StreamIdClient| undefined} */
    streamIdClient: undefined,
    /** @type {StreamControlable|undefined} */
    streamControlable: undefined,

    /** @type {Array<{datagram: Uint8Array, id: bigint, promise: PromiseWithResolvers<bigint>}>} */
    datagramsWaiting: [],
    datagramsIdNext: 1n,
    /** @type {Array<{priority: {sendOrder: number, sendGroupId: bigint}, stream: CapsuleWebTransportStream}>} */
    orderUniStreams: [],
    /** @type {Array<{priority: {sendOrder: number, sendGroupId: bigint}, stream: CapsuleWebTransportStream}>} */
    orderBiStreams: [],

    /** @type {PromiseWithResolvers<void>} */
    closedPromise: PromiseWithResolvers(),

    /** @type {NativeWebTransportSessionStreamCreator["stats"]| undefined} */
    stats: undefined,

    /** @type {NativeWebTransportSessionStreamCreator["connection"]| undefined} */
    connection: undefined,

    closed: false,

    /** @type {PromiseWithResolvers<void>} */
    openedPromise: PromiseWithResolvers(),

    /** @type {OnDatagramCallback | undefined} */
    ondatagram: undefined,
    /** @type {OnWTSessionCloseCallback | undefined} */
    onwtsessionclose: undefined,
    /** @type {OnSessionErrorCallback | undefined} */
    onerror: undefined,
    /** @type {OnGoawayCallback | undefined} */
    ongoaway: undefined,
    /** @type {OnStreamCallback | undefined} */
    onstream: undefined,
  };
  /**
   * @param {{isclient:boolean,
   * createParser: CreateParserFunction
   * sendWindowOffset: bigint,
   * receiveWindowOffset: bigint,
   * shouldAutoTuneReceiveWindow: boolean
   * receiveWindowSizeLimit: bigint,
   * initialBidirectionalSendStreams: bigint,
   * initialBidirectionalReceiveStreams: bigint,
   * initialUnidirectionalSendStreams: bigint,
   * initialUnidirectionalReceiveStreams: bigint}} args
   */
  constructor({
    isclient,
    createParser,
    sendWindowOffset,
    receiveWindowOffset,
    shouldAutoTuneReceiveWindow,
    receiveWindowSizeLimit,
    initialBidirectionalSendStreams,
    initialBidirectionalReceiveStreams,
    initialUnidirectionalSendStreams,
    initialUnidirectionalReceiveStreams,
  }) {
    const inner = this.#inner;
    inner.capsParser = createParser(this, this.#capsParserControlable);
    if (!inner.capsParser.initialParametersMandatory()) {
      inner.openedPromise.resolve();
    }
    inner.isclient = isclient;
    inner.flowController = new FlowController({
      tocontrol: this.#flowControlable,
      sendWindowOffset,
      receiveWindowOffset,
      shouldAutoTuneReceiveWindow,
      receiveWindowSizeLimit,
    });
    inner.streamIdMngrUni = new StreamIdManager({
      delegate: this.#streamIdClient,
      unidirectional: true,
      isclient,
      maxAllowedIncomingStreams: initialUnidirectionalReceiveStreams,
      maxAllowedOutgoingStreams: initialUnidirectionalSendStreams,
    });
    inner.streamIdMngrBi = new StreamIdManager({
      delegate: this.#streamIdClient,
      unidirectional: false,
      isclient,
      maxAllowedIncomingStreams: initialBidirectionalReceiveStreams,
      maxAllowedOutgoingStreams: initialBidirectionalSendStreams,
    });

    this.#maySendInitialParameters();

    /*
    if (stream) {
      processnextTick(() => {
        this.jsobj.onReady({})
      })
    }
      */
  }

  /** @param {WebTransportCapsules} wtCapsules */
  [kSetCapsules](wtCapsules) {
    this.#inner.wtCapsules = wtCapsules;
  }

  /** @returns {Promise<void>} */
  get opened() {
    return this.#inner.openedPromise.promise;
  }

  #maySendInitialParameters() {
    const inner = this.#inner;
    let skip = false; // Skips the initial parameters at environment with settings
    if (typeof process !== 'undefined') {
      if (process.version) {
        const majorVersion = NumberParseInt(
          process.version.split('.')[0].substring(1),
        );
        if (majorVersion >= 20) skip = true;
      }
    }
    if (
      !inner.capsParser ||
      !inner.flowController ||
      !inner.streamIdMngrBi ||
      !inner.streamIdMngrUni
    )
      throw new ERR_INVALID_STATE(
        'No capsParser etc set in sendInitialParameters',
      );
    if (!skip || inner.capsParser.initialParametersMandatory()) {
      inner.flowController.sendWindowUpdate();
      inner.streamIdMngrBi.sendMaxStreamsFrameInitial();
      inner.streamIdMngrUni.sendMaxStreamsFrameInitial();
    }
  }

  /**
   * Send a datagram. The id of the sent datagram will be returned.
   * @param {Uint8Array} datagram
   * @returns {Promise<bigint>}
   */
  sendDatagram(datagram) {
    const inner = this.#inner;
    if (inner.closed) throw new ERR_INVALID_STATE('Session is closed');
    if (!inner.capsParser)
      throw new ERR_INVALID_STATE('No capsParser in writeDatagrams');
    if (!inner.wtCapsules)
      throw new ERR_INVALID_STATE('No wtCapsule in writeDatagrams');
    const length = TypedArrayPrototypeGetByteLength(datagram);
    if (length > this.#getMaxDatagramSize())
      return PromiseResolve(kNilDatagramId);
    const id = inner.datagramsIdNext++;
    if (inner.capsParser.blocked) {
      /** @type {PromiseWithResolvers<bigint>} */
      const promise = PromiseWithResolvers();
      inner.datagramsWaiting.push({ datagram, id, promise });
      inner.wtCapsules.scheduleDrainWrites();
      return promise.promise;
    }
    inner.capsParser.writeCapsule({
      type: WebTransportCapsules.DATAGRAM,
      headerVints: [],
      payload: [datagram],
    });
    debug(`datagram ${id} sent with ${length} bytes`);
    return PromiseResolve(id);
  }

  #trySendingUnidirectionalStreams() {
    const inner = this.#inner;
    if (!inner.streamIdMngrUni || !inner.capsParser || !inner.wtCapsules) return;
    while (
      inner.orderUniStreams.length > 0 &&
      inner.streamIdMngrUni.canOpenNextOutgoingStream()
    ) {
      const streamid = inner.streamIdMngrUni.getNextOutgoingStreamId();
      const item = inner.orderUniStreams.shift();
      if (!item) {
        throw new ERR_INVALID_STATE('Expected item in orderUniStreams');
      }
      const { priority, stream } = item;
      stream[kSetStreamId](streamid);
      inner.capsParser.writeCapsule({
        type: WebTransportCapsules.WT_STREAM_WOFIN,
        headerVints: [streamid],
        payload: undefined,
      });
      inner.wtCapsules.registerNewStream(
        stream,
        streamid,
        priority || { sendGroupId: 0n, sendOrder: 0 },
        false,
      );
    }
  }

  /**
   * Creates a new unidirectional stream on this session. If the session
   * does not allow new streams to be opened, an error will be thrown.
   * If the stream cannot be opened on the wire yet, it is returned in a
   * pending state.
   * @param {object} options
   * @param {bigint} [options.sendGroupId]
   * @param {number} [options.sendOrder]
   * @param {boolean} [options.incremental]
   * @param {boolean} [options.waitUntilAvailable]
   * @param {NativeWebTransportSessionControl} [options.webtransportSession]
   * @param {number} [options.budget]
   * @returns {CapsuleWebTransportStream}
   */
  // @ts-ignore
  createUnidirectionalStream(options = kEmptyObject) {
    const inner = this.#inner;

    validateObject(options, 'options');
    const {
      sendGroupId = 0n,
      sendOrder = 0,
      waitUntilAvailable = true,
      // @ts-ignore
      incremental = false,
      webtransportSession,
      budget,
    } = options;

    validateBoolean(incremental, 'options.incremental');
    validateBoolean(waitUntilAvailable, 'options.waitUntilAvailable');
    if (typeof sendGroupId !== 'bigint')
      throw new ERR_INVALID_ARG_TYPE(
        'options.sendGroupId',
        'bigint',
        sendGroupId,
      );
    validateInteger(sendOrder, 'options.sendOrder');

    if (webtransportSession !== this)
      throw new ERR_INVALID_ARG_VALUE(
        'It is unsupported to create a stream for another session',
      );
    if (!inner.streamIdMngrUni)
      throw new ERR_INVALID_STATE(
        'streamIdMngrUni not inited, when creating stream',
      );
    if (!inner.flowController)
      throw new ERR_INVALID_STATE(
        'flowController not inited, when creating stream',
      );
    if (!inner.capsParser)
      throw new ERR_INVALID_STATE(
        'CapsuleParser not inited, when creating stream',
      );
    if (!inner.wtCapsules)
      throw new ERR_INVALID_STATE(
        'WebtransportCapsules not inited, when creating stream',
      );
    const canopen = inner.streamIdMngrUni.canOpenNextOutgoingStream();
    const maxset = inner.streamIdMngrUni.isMaxStreamSet(); // We block if the maxsetting did not arrive

    if (canopen || waitUntilAvailable || !maxset) {
      const stream = createStream({
        unidirectional: true,
        incoming: false,
        sessionControl: this.#streamControlable,
        budget,
        capsuleParser: inner.capsParser,
        wtCapsules: inner.wtCapsules,
        sessionFlowController: inner.flowController,
        streamIdManager: inner.streamIdMngrUni,
        sendGroupId: sendGroupId,
        sendOrder: sendOrder,
      });

      inner.orderUniStreams.push({
        priority: { sendGroupId: sendGroupId, sendOrder: sendOrder },
        stream,
      });
      this.#trySendingUnidirectionalStreams();
      return stream;
    }
    throw new ERR_CAPSULE_WEBTRANSPORT_OPEN_STREAM_FAILED();
  }

  #trySendingBidirectionalStreams() {
    const inner = this.#inner;
    if (!inner.streamIdMngrBi || !inner.capsParser || !inner.wtCapsules) return;
    while (
      inner.orderBiStreams.length > 0 &&
      inner.streamIdMngrBi.canOpenNextOutgoingStream()
    ) {
      const streamid = inner.streamIdMngrBi.getNextOutgoingStreamId();
      const item = inner.orderBiStreams.shift();
      if (!item) {
        throw new ERR_INVALID_STATE('Expected item in orderBiStreams');
      }
      const { priority, stream } = item;
      inner.capsParser.writeCapsule({
        type: WebTransportCapsules.WT_STREAM_WOFIN,
        headerVints: [streamid],
        payload: undefined,
      });
      stream[kSetStreamId](streamid);
      inner.wtCapsules.registerNewStream(
        stream,
        streamid,
        priority || { sendGroupId: 0n, sendOrder: 0 },
        false,
      );
    }
  }

  /**
   * Creates a new bidirectional stream on this session. If the session
   * does not allow new streams to be opened, an error will be thrown.
   * If the stream cannot be opened on the wire yet, it is returned in a
   * pending state.
   * @param {object} options
   * @param {bigint} [options.sendGroupId]
   * @param {number} [options.sendOrder]
   * @param {boolean} [options.incremental]
   * @param {boolean} [options.waitUntilAvailable]
   * @param {NativeWebTransportSessionControl} [options.webtransportSession]
   * @param {number} [options.budget]
   * @returns {CapsuleWebTransportStream}
   */
  // @ts-ignore
  createBidirectionalStream(options = kEmptyObject) {
    const inner = this.#inner;

    validateObject(options, 'options');
    const {
      sendGroupId = 0n,
      sendOrder = 0,
      waitUntilAvailable = true,
      // @ts-ignore
      incremental = false,
      webtransportSession,
      budget,
    } = options;

    validateBoolean(incremental, 'options.incremental');
    validateBoolean(waitUntilAvailable, 'options.waitUntilAvailable');
    if (typeof sendGroupId !== 'bigint')
      throw new ERR_INVALID_ARG_TYPE(
        'options.sendGroupId',
        'bigint',
        sendGroupId,
      );
    validateInteger(sendOrder, 'options.sendOrder');

    if (webtransportSession !== this)
      throw new ERR_INVALID_ARG_VALUE(
        'It is unsupported to create a stream for another session',
      );
    if (!inner.streamIdMngrBi)
      throw new ERR_INVALID_STATE(
        'streamIdMngrBi not inited, when creating stream',
      );
    if (!inner.flowController)
      throw new ERR_INVALID_STATE(
        'flowController not inited, when creating stream',
      );
    if (!inner.capsParser)
      throw new ERR_INVALID_STATE(
        'CapsuleParser not inited, when creating stream',
      );
    if (!inner.wtCapsules)
      throw new ERR_INVALID_STATE(
        'WebtransportCapsules not inited, when creating stream',
      );
    const canopen = inner.streamIdMngrBi.canOpenNextOutgoingStream();
    const maxset = inner.streamIdMngrBi.isMaxStreamSet(); // We block if the maxsetting did not arrive

    if (webtransportSession !== this)
      throw new ERR_INVALID_ARG_VALUE(
        'It is unsupported to create a stream for another session',
      );
    if (canopen || waitUntilAvailable || !maxset) {
      const stream = createStream({
        unidirectional: false,
        incoming: false,
        sessionControl: this.#streamControlable,
        budget,
        capsuleParser: inner.capsParser,
        wtCapsules: inner.wtCapsules,
        sessionFlowController: inner.flowController,
        streamIdManager: inner.streamIdMngrBi,
        sendGroupId: sendGroupId ?? 0n,
        sendOrder: sendOrder ?? 0,
      });

      inner.orderBiStreams.push({
        priority: { sendGroupId: sendGroupId ?? 0n, sendOrder: sendOrder ?? 0 },
        stream,
      });
      this.#trySendingBidirectionalStreams();
      return stream;
    }
    throw new ERR_CAPSULE_WEBTRANSPORT_OPEN_STREAM_FAILED();
  }

  #getMaxDatagramSize() {
    // This is completely arbitrary. We do not have a real restriction, but we
    // choose more than quiche to make things interesting.
    return 16384;
  }

  /**
   * Only for webtransport session streams
   * Closes the webtransport session stream, and also closes
   * connected datastream internally.
   * @param {number|undefined} code optional error code
   * @param {string|undefined} msg optional error message truncated to 1024 bytes
   */
  closeWebtransportSessionStream(code, msg) {
    const inner = this.#inner;
    if (!inner.capsParser) return;
    if (msg !== undefined) {
      validateString(msg, 'msg');
    }
    if (code !== undefined) {
      validateInteger(code, 'code');
    }
    inner.capsParser.sendClose({ code: code ?? 0, reason: msg ?? '' }); // This includes for ws closing the session!
    // should also close the stream
    inner.datagramsWaiting.forEach((el) =>
      el.promise.reject(
        new ERR_INVALID_STATE(msg ?? 'Webtransport Session was closed'),
      ),
    );
    inner.closed = true;
    inner.closedPromise.resolve();
  }

  // This comes from quic session, may be we should also close the underlying stream ?
  /**
   * @param {object} [options]
   * @param {bigint|number} [options.code]
   * @param {'transport'|'application'} [options.type]
   * @param {string} [options.reason]
   */
  // @ts-ignore
  close(options = kEmptyObject) {
    const { code = 0, type = 'transport', reason } = options;
    validateInteger(code, 'options.code');
    // @ts-ignore
    validateOneOf(type, 'options.type', ['transport', 'application']);
    if (reason !== undefined) {
      validateString(reason, 'options.reason');
    }
    const inner = this.#inner;
    if (inner.closed) return;
    this.closeWebtransportSessionStream(Number(code), reason);
    inner.closed = true;
  }

  /**
   * @type {FlowControlable}
   */
  get #flowControlable() {
    const inner = this.#inner;
    if (inner.flowControlable) return inner.flowControlable;

    const session = this;

    /**
     * @param {bigint} windowOffset
     */
    function sendBlocked(windowOffset) {
      if (!inner.capsParser) return;
      inner.capsParser.writeCapsule({
        type: WebTransportCapsules.WT_DATA_BLOCKED,
        headerVints: [windowOffset],
        payload: undefined,
      });
    }

    function connected() {
      return !inner.closed;
    }

    /**
     * @param {bigint} windowOffset
     */
    function sendWindowUpdate(windowOffset) {
      if (!inner.capsParser) return;
      inner.capsParser.writeCapsule({
        type: WebTransportCapsules.WT_MAX_DATA,
        headerVints: [windowOffset],
        payload: undefined,
      });
    }

    /**
     * @param {{ code: number, reason: string }} arg
     */
    function closeConnection({ code, reason }) {
      session.#closeConnection({ code, reason });
    }

    function smoothedRtt() {
      return session.#smoothedRtt();
    }

    inner.flowControlable = {
      closeConnection,
      connected,
      sendBlocked,
      sendWindowUpdate,
      smoothedRtt,
    };
    return inner.flowControlable;
  }

  get #capsParserControlable() {
    const inner = this.#inner;
    if (inner.capsParserControlable) return inner.capsParserControlable;

    const session = this;

    /**
     * @param {Uint8Array} datagram
     */
    function receiveDatagram(datagram) {
      session.ondatagram?.(datagram);
    }

    function receivedGoaway() {
      session.ongoaway?.();
    }

    /**
     * @param {CapsuleWebTransportStream} stream
     */
    function receiveNewStream(stream) {
      inner.onstream?.call(session, stream);
    }

    /**
     * @param {{ code: number, reason: string }} arg
     */
    function closeConnection({ code, reason }) {
      session.#closeConnection({ code, reason });
    }

    /**
     * @param {{ code: number, reason: string }} arg
     */
    function receiveClose({ code, reason }) {
      // Called in case of failure in parsing or flowcontrol
      inner.openedPromise.resolve();
      inner.onwtsessionclose?.call(session, code, reason);
    }

    /**
     * @param {any} error
     * @returns {void}
     */
    function receiveError(error) {
      inner.onerror?.call(session, error);
    }

    function notifyReady() {
      inner.openedPromise.resolve();
    }

    function trySendingBidirectionalStreams() {
      session.#trySendingBidirectionalStreams();
    }

    function trySendingUnidirectionalStreams() {
      session.#trySendingUnidirectionalStreams();
    }

    function drainWrites() {
      if (!inner.capsParser) return;
      if (!inner.wtCapsules) return;
      while (!inner.capsParser.blocked && inner.datagramsWaiting.length > 0) {
        const outChunk = inner.datagramsWaiting.shift();
        if (outChunk?.datagram) {
          inner.capsParser.writeCapsule({
            type: WebTransportCapsules.DATAGRAM,
            headerVints: [],
            payload: [outChunk.datagram],
          });
          outChunk.promise.resolve(outChunk.id);
        } else {
          // should never happen
          outChunk?.promise.reject(new ERR_INVALID_STATE('internal error'));
        }
      }
      if (inner.datagramsWaiting.length > 0) {
        inner.wtCapsules.scheduleDrainWrites();
      }
    }

    const controlable = (inner.capsParserControlable = {
      closeConnection,
      drainWrites,
      receiveClose,
      receiveDatagram,
      receiveError,
      receivedGoaway,
      receiveNewStream,
      trySendingBidirectionalStreams,
      trySendingUnidirectionalStreams,
      notifyReady,
      get receiveWindowSize() {
        return inner.flowController?.receiveWindowSize ?? 0n;
      },
      /**
       * @type {StreamIdManager}
       */
      get streamIdMngrBi() {
        // @ts-ignore
        return inner.streamIdMngrBi;
      },
      /**
       * @type {StreamIdManager}
       */
      get streamIdMngrUni() {
        // @ts-ignore
        return inner.streamIdMngrUni;
      },
      /**
       * @type {FlowController}
       */
      get flowController() {
        // @ts-ignore
        return inner.flowController;
      },
      /**
       * @type {StreamControlable}
       */
      get streamSessionControl() {
        return inner.streamControlable ?? session.#streamControlable;
      },
      get blocked() {
        return inner.capsParser?.blocked ?? true;
      },
    });

    return controlable;
  }

  get #streamControlable() {
    const inner = this.#inner;
    if (inner.streamControlable) return inner.streamControlable;

    const session = this;

    /**
     * @param {{ code: number, reason: string }} arg
     */
    function closeConnection({ code, reason }) {
      session.#closeConnection({ code, reason });
    }

    const controlable = (inner.streamControlable = {
      closeConnection,
      get connected() {
        return !inner.closed;
      },
      get smoothedRtt() {
        return BigInt(session.#smoothedRtt());
      },
    });
    return controlable;
  }

  /**
   * @param {{ code: number, reason: string }} arg
   */
  #closeConnection({ code, reason }) {
    // Called in case of failure in parsing or flowcontrol
    this.#inner.onwtsessionclose?.call(this, code, reason);
    this.closeWebtransportSessionStream(code, reason);
  }

  #smoothedRtt() {
    const inner = this.#inner;
    let toret = inner.capsParser?.smoothedRtt ?? 25;
    toret = MathCeil(toret / 25) * 25; // To do be to accurate!
    return toret;
  }

  get #streamIdClient() {
    const inner = this.#inner;
    if (inner.streamIdClient) return inner.streamIdClient;

    // const session = this

    /**
     * @returns {boolean}
     */
    function canSendMaxStreams() {
      return true;
    }

    /**
     * @param {bigint} maxStreams
     * @param {boolean} unidirectional
     */
    function sendMaxStreams(maxStreams, unidirectional) {
      if (!inner.capsParser) return;
      inner.capsParser.writeCapsule({
        type: unidirectional ?
          WebTransportCapsules.WT_MAX_STREAMS_UNIDI :
          WebTransportCapsules.WT_MAX_STREAMS_BIDI,
        headerVints: [maxStreams],
        payload: undefined,
      });
    }

    const streamIdClient = (inner.streamIdClient = {
      sendMaxStreams,
      canSendMaxStreams,
    });
    return streamIdClient;
  }

  /** @type {OnDatagramCallback} */
  get ondatagram() {
    // @ts-ignore
    return this.#inner.ondatagram;
  }

  set ondatagram(fn) {
    const inner = this.#inner;
    if (fn === undefined) {
      inner.ondatagram = undefined;
    } else {
      validateFunction(fn, 'ondatagram');
      inner.ondatagram = FunctionPrototypeBind(fn, this);
    }
  }

  /** @type {OnWTSessionCloseCallback} */
  get onwtsessionclose() {
    // @ts-ignore
    return this.#inner.onwtsessionclose;
  }

  set onwtsessionclose(fn) {
    const inner = this.#inner;
    if (fn === undefined) {
      inner.onwtsessionclose = undefined;
    } else {
      validateFunction(fn, 'onwtsessionclose');
      inner.onwtsessionclose = FunctionPrototypeBind(fn, this);
    }
  }

  /** @type {OnSessionErrorCallback} */
  get onerror() {
    // @ts-ignore
    return this.#inner.onerror;
  }

  set onerror(fn) {
    const inner = this.#inner;
    if (fn === undefined) {
      inner.onerror = undefined;
    } else {
      validateFunction(fn, 'onerror');
      inner.onerror = FunctionPrototypeBind(fn, this);
    }
  }

  /** @type {OnGoawayCallback} */
  get ongoaway() {
    // @ts-ignore
    return this.#inner.ongoaway;
  }

  set ongoaway(fn) {
    const inner = this.#inner;
    if (fn === undefined) {
      inner.ongoaway = undefined;
    } else {
      validateFunction(fn, 'ongoaway');
      inner.ongoaway = FunctionPrototypeBind(fn, this);
    }
  }

  /** @type {OnStreamCallback} */
  get onstream() {
    // @ts-ignore
    return this.#inner.onstream;
  }

  set onstream(fn) {
    const inner = this.#inner;
    if (fn === undefined) {
      inner.onstream = undefined;
    } else {
      validateFunction(fn, 'onstream');
      inner.onstream = FunctionPrototypeBind(fn, this);
    }
  }

  get closed() {
    return this.#inner.closedPromise.promise;
  }

  get id() {
    return null;
  }

  /** @type {NativeWebTransportSessionStreamCreator["stats"]} */
  get stats() {
    const inner = this.#inner;
    if (inner.stats) return inner.stats;
    const session = this;

    inner.stats = {
      get bytesReceived() {
        return inner.flowController?.bytesConsumed ?? 0n;
      },
      get bytesSent() {
        return inner.flowController?.bytesSent ?? 0n;
      },
      get smoothedRtt() {
        return BigInt(session.#smoothedRtt());
      },
      get datagramsLost() {
        return 0n;
      },
      get minRtt() {
        return 0n;
      },
      get rttVar() {
        return 0n;
      },
    };
    return inner.stats;
  }

  /**  @type {NativeWebTransportSessionStreamCreator["connection"]} */
  get connection() {
    const inner = this.#inner;
    if (inner.connection) return inner.connection;
    const session = this;
    inner.connection = {
      remoteTransportParams: {
        get maxDatagramFrameSize() {
          return BigInt(session.#getMaxDatagramSize());
        },
      },
      get streamId() {
        return inner.capsParser?.streamId ?? null;
      },
      /**
       * @param {number} length
       * @param {string} label
       * @param {Uint8Array} [context]
       * @returns {Uint8Array | undefined}
       */
      exportKeyingMaterial(length, label, context) {
        return inner.capsParser?.exportKeyingMaterial(length, label, context);
      },
    };
    return inner.connection;
  }
}

exports.CapsuleWebTransportSession = CapsuleWebTransportSession;
