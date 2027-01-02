'use strict';

const {
  ArrayBuffer,
  ArrayBufferIsView,
  ArrayBufferPrototypeSlice,
  ArrayIsArray,
  ArrayPrototypePush,
  ArrayPrototypeShift,
  Boolean,
  DataView,
  DataViewPrototypeGetBuffer,
  DataViewPrototypeGetByteLength,
  DataViewPrototypeGetByteOffset,
  DataViewPrototypeSetBigUint64,
  Int8Array,
  MathMin,
  MathTrunc,
  Number,
  NumberIsFinite,
  NumberIsNaN,
  ObjectDefineProperties,
  ObjectEntries,
  PromisePrototypeThen,
  PromiseWithResolvers,
  RegExpPrototypeExec,
  SafeMap,
  SafeSet,
  String,
  StringPrototypeSlice,
  StringPrototypeStartsWith,
  Symbol,
  TypedArrayPrototypeGetBuffer,
  TypedArrayPrototypeGetByteLength,
  TypedArrayPrototypeGetByteOffset,
  TypedArrayPrototypeSet,
  Uint8Array,
  Uint8ClampedArray,
  globalThis: primordialGlobalThis,
} = primordials;

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
    ERR_INVALID_STATE,
    ERR_OUT_OF_RANGE,
  },
} = require('internal/errors');
const {
  validateDictionary,
  validateInteger,
  validateNumber,
} = require('internal/validators');
const { ReadableStream } = require('internal/webstreams/readablestream');
const { WritableStream } = require('internal/webstreams/writablestream');

const {
  DOMException,
  Headers,
  TextEncoder,
  console,
  performance,
  setTimeout,
} = primordialGlobalThis;

const {
  HttpWTStream,
  kErrorReceiveStream,
  kErrorSendStream,
  kSendGroupId,
} = require('internal/webtransport/common/stream');
const {
  createDOMException,
  isStreamLimitError,
  lazyWebTransportException,
  mapTransportError,
} = require('internal/webtransport/common/error');
const { logger } = require('internal/webtransport/common/utils');
const { canByteStream } = require('internal/webtransport/common/features');
const {
  readVarInt,
  writeVarInt,
  lengthVarInt,
} = require('internal/capsules/index');

// === SHARED WEBTRANSPORT COMMON CODE ===

const pid = typeof process !== 'undefined' ? process.pid : 0;
const log = logger(`webtransport:httpwtsession(${pid})`);
const textEncoder = new TextEncoder();

/**
 * Truncate string to maximal UTF-16 code-unit prefix whose UTF-8 encoded byte length <= maxBytes
 * @param {string} str
 * @param {number} maxBytes
 * @returns {string}
 */
function truncateUtf8(str, maxBytes) {
  const { read } = textEncoder.encodeInto(str, new Uint8Array(maxBytes));
  return StringPrototypeSlice(str, 0, read);
}

/**
 * Copies bytes from a BufferSource into a new Uint8Array.
 * @param {BufferSource} source
 * @param {string} name
 * @returns {Uint8Array}
 */
function copyBufferSource(source, name) {
  if (source instanceof ArrayBuffer) {
    return new Uint8Array(ArrayBufferPrototypeSlice(source, 0));
  }
  if (ArrayBufferIsView(source)) {
    if (source instanceof DataView) {
      const byteOffset = DataViewPrototypeGetByteOffset(source);
      return new Uint8Array(
        ArrayBufferPrototypeSlice(
          DataViewPrototypeGetBuffer(source),
          byteOffset,
          byteOffset + DataViewPrototypeGetByteLength(source),
        ),
      );
    }
    const byteOffset = TypedArrayPrototypeGetByteOffset(source);
    return new Uint8Array(
      ArrayBufferPrototypeSlice(
        TypedArrayPrototypeGetBuffer(source),
        byteOffset,
        byteOffset + TypedArrayPrototypeGetByteLength(source),
      ),
    );
  }
  throw new ERR_INVALID_ARG_TYPE(name, 'BufferSource', source);
}

/**
 * @typedef {import('./stream.js').NativeWebTransportStream} NativeWebTransportStream
 * @typedef {import('./stream.js').WebTransportSendStream} WebTransportSendStream
 * @typedef {import('./stream.js').WebTransportReceiveStream} WebTransportReceiveStream
 * @typedef {import('./stream.js').WebTransportSendGroup} WebTransportSendGroup
 */

/**
 * @typedef {object} HttpWTSessionVisitorEventBase
 * @property {boolean} [reliable] Whether the underlying transport is reliable-only (e.g. HTTP/2 fallback).
 * @property {number} sendBudget Initial send budget available for opening streams.
 */

/**
 * @typedef {HttpWTSessionVisitorEventBase & {
 *   control: NativeWebTransportSessionControl,
 *   creator: NativeWebTransportSessionStreamCreator
 * }} HttpWTSessionVisitorEventCurrent
 */

/**
 * @typedef {object} SetSessionObjArgs
 * @property {NativeWebTransportSessionControl} control Control stream interface for the WebTransport session.
 * @property {NativeWebTransportSessionStreamCreator} creator Underlying stream creator (e.g. a QuicSession) interface.
 * @property {boolean} [reliable] Whether the underlying transport is reliable-only.
 * @property {object} [responseHeader] HTTP/3 response headers received for the session handshake.
 * @property {boolean} isclient Whether this session represents the client side.
 * @property {number} sendBudget Initial send budget available for opening streams.
 */

/**
 * @typedef {(args: SetSessionObjArgs) => void} SetSessionObjCallback
 */

/**
 * @typedef {(evt: { success: boolean }) => void} OnClientConnectedCallback
 */

/**
 * @typedef {object} SessionCloseEvent
 * @property {number} errorcode Application error code with which the session closed.
 * @property {string} error Error reason string with which the session closed.
 */

/**
 * This interface matches a subset of QuicSession properties
 * @typedef {object} NativeWebTransportSessionStreamCreator
 * @property {{
 *   readonly bytesReceived: bigint,
 *   readonly bytesSent: bigint,
 *   readonly minRtt: bigint,
 *   readonly rttVar: bigint,
 *   readonly smoothedRtt: bigint,
 *   readonly datagramsLost: bigint
 * }} stats Low-level session statistics.
 * @property {object} connection Connection-level metadata and operations.
 * @property {object} connection.remoteTransportParams Transport parameters advertised by the remote peer.
 * @property {bigint} connection.remoteTransportParams.maxDatagramFrameSize
 *   Maximum datagram frame size supported by the remote peer.
 * @property {bigint | null} [connection.streamId] Stream ID associated with the connection, if applicable.
 * @property {ExportKeyingMaterialFunction} [connection.exportKeyingMaterial]
 *   Exports TLS keying material from the underlying connection.
 * @property {(this: NativeWebTransportSessionStreamCreator, error: any) => void} onerror
 *   Callback invoked on a session-level error.
 * @property {(this: NativeWebTransportSessionStreamCreator) => void} ongoaway
 *   Callback invoked when a GOAWAY frame is received.
 * @property {(this: NativeWebTransportSessionStreamCreator, stream: NativeWebTransportStream) => void} onstream
 *   Callback invoked when an incoming stream is opened.
 * @property {(this: NativeWebTransportSessionStreamCreator, datagram: Uint8Array) => void} ondatagram
 *   Callback invoked when a datagram is received.
 * @property {(option: {
 *   incremental: boolean,
 *   waitUntilAvailable: boolean,
 *   budget: number,
 *   sendGroupId: bigint,
 *   sendOrder: number,
 *   webtransportSession: NativeWebTransportSessionControl
 * }) => NativeWebTransportStream} createBidirectionalStream Creates a new outgoing bidirectional stream.
 * @property {(option: {
 *   incremental: boolean,
 *   waitUntilAvailable: boolean,
 *   budget: number,
 *   sendGroupId: bigint,
 *   sendOrder: number,
 *   webtransportSession: NativeWebTransportSessionControl
 * }) => NativeWebTransportStream} createUnidirectionalStream Creates a new outgoing unidirectional stream.
 * @property {(datagram: Uint8Array) => Promise<bigint>} sendDatagram Sends an unreliable datagram on the session.
 * @property {(option?: {
 *   code?: bigint | number,
 *   type?: 'transport' | 'application',
 *   reason?: string
 * }) => void} close Closes the underlying session.
 */

/**
 * @typedef {(
 *   length: number,
 *   label: string,
 *   context?: Uint8Array
 * ) => Uint8Array | Promise<Uint8Array> | undefined} ExportKeyingMaterialFunction
 * @typedef {(
 *   this: NativeWebTransportSessionControl,
 *   code: number,
 *   reason: string | undefined
 * ) => void} OnWtSessionCloseFunction
 */

/**
 * This interface matches a subset of QuicStream properties
 * related to the control of a WebTransport session
 * @typedef {object} NativeWebTransportSessionControl
 * @property {(this: NativeWebTransportSessionControl, error: any) => void} onerror
 *   Callback invoked when an error occurs on the control stream.
 * @property {(this: NativeWebTransportSessionStreamCreator, datagram: Uint8Array) => void} ondatagram
 *   Callback invoked when a datagram is received on the session.
 * @property {OnWtSessionCloseFunction} onwtsessionclose
 *   Callback invoked when the WebTransport session close capsule is received.
 * @property {bigint | null} id Stream id of the control stream.
 * @property {Promise<void>} opened Promise that resolves when the control session finishes startup.
 * @property {Promise<void>} closed Promise that resolves when the control stream closes.
 * @property {(code: number, reason: string | undefined) => void} closeWebtransportSessionStream
 *   Sends a close message and closes the WebTransport session.
 * @property {(datagram: Uint8Array) => Promise<bigint>} sendDatagram
 *   Sends a datagram associated with this WebTransport session.
 */

/**
 * @see https://www.w3.org/TR/webtransport/#dom-webtransport-state-slot
 * @typedef {'connecting' | 'connected' | 'draining' | 'closed' | 'failed'} WebTransportSessionState
 */

/**
 * @typedef {'pending' | 'reliable-only' | 'supports-unreliable'} WebTransportReliabilityMode
 */

/**
 * @typedef {'default' | 'throughput' | 'low-latency'} WebTransportCongestionControl
 */

/**
 * @typedef {object} WebTransportCloseInfo
 * @property {number} [closeCode] The error code send.
 * @property {string} [reason] The reason string send.
 */

/**
 * @typedef {object} WebTransportDatagramStats
 * @property {number} expiredIncoming The number of incoming datagrams dropped due to exceeding `incomingMaxAge`.
 * @property {number} expiredOutgoing The number of outgoing datagrams dropped due to exceeding `outgoingMaxAge`.
 * @property {number} droppedIncoming Incoming datagrams dropped due to exceeding `incomingMaxBufferedDatagrams`.
 * @property {number} lostOutgoing The number of outgoing datagrams declared lost.
 */

/**
 * @typedef {object} WebTransportConnectionStats
 * @property {number} bytesSent The total number of bytes sent on the underlying Qconnection.
 * @property {number} [bytesSentOverhead] The total number of bytes sent that are not application data.
 * @property {number} [bytesAcknowledged] The total number of bytes sent that have been acknowledged by the peer.
 * @property {number} [packetsSent] The total number of packets sent on the underlying connection.
 * @property {number} [bytesLost] The total number of bytes declared lost on the underlying connection.
 * @property {number} [packetsLost] The total number of packets declared lost on the underlying connection.
 * @property {number} bytesReceived The total number of bytes received on the underlying connection.
 * @property {number} [packetsReceived] The total number of packets received on the underlying connection.
 * @property {number} smoothedRtt The smoothed round-trip time estimate in milliseconds.
 * @property {number} rttVariation The round-trip time variation in milliseconds.
 * @property {number} minRtt The minimum observed round-trip time in milliseconds.
 * @property {WebTransportDatagramStats} datagrams Statistics about datagrams sent and received on this session.
 * @property {number | null} [estimatedSendRate] The estimated send rate in bits per second, or null if unavailable.
 * @property {boolean} atSendCapacity Whether the connection is currently at its send capacity.
 */

/**
 * @typedef {WritableStream & {
 *   sendGroup: WebTransportSendGroup | null,
 *   sendOrder: number
 * }} WebTransportDatagramsWritable
 */

/**
 * @typedef {object} WebTransportSendOptions
 * @property {WebTransportSendGroup | null} [sendGroup] The send group to associate with the stream or datagram writer.
 * @property {number} [sendOrder] The send order priority relative to other streams in the same send group.
 */

/**
 * @typedef {object} WebTransportDatagramDuplexStream
 * @property {(options?: WebTransportSendOptions) => WebTransportDatagramsWritable} createWritable
 *   Creates a writable stream for sending datagrams.
 * @property {ReadableStream<Uint8Array>} readable A readable stream of incoming datagrams.
 * @property {number} maxDatagramSize The maximum size in bytes of a single outgoing datagram.
 * @property {number | null} incomingMaxAge Max age in ms for incoming buffered datagrams before expiration.
 * @property {number} outgoingMaxAge Maximum age in milliseconds for outgoing buffered datagrams before expiration.
 * @property {number} incomingMaxBufferedDatagrams Maximum number of incoming datagrams to buffer.
 * @property {number} outgoingMaxBufferedDatagrams Maximum number of outgoing datagrams to buffer.
 */

/**
 * @typedef {object} WebTransportBidirectionalStream
 * @property {WebTransportReceiveStream} readable The readable side of the bidirectional stream.
 * @property {WebTransportSendStream} writable The writable side of the bidirectional stream.
 */

/**
 * @typedef {object} WebTransportSendStreamOptions
 * @property {WebTransportSendGroup | null} [sendGroup] The send group to associate with the stream.
 * @property {number} [sendOrder] The send order priority relative to other streams.
 * @property {boolean} [waitUntilAvailable] Whether to wait until flow control allows opening the stream.
 */

/**
 * @typedef {(
 *   label: BufferSource,
 *   context: BufferSource,
 *   outputLength: number
 * ) => Promise<Uint8Array>} ExportKeyingMaterialMethod
 * @typedef {(opts?: WebTransportSendStreamOptions) => Promise<WebTransportBidirectionalStream>} CreateBidiStreamMethod
 * @typedef {object} WebTransportSession
 * @property {() => Promise<WebTransportConnectionStats>} getStats
 *   Gathers statistics about the underlying WebTransport connection.
 * @property {ExportKeyingMaterialMethod} exportKeyingMaterial Exports TLS keying material for the session.
 * @property {Promise<void>} ready Promise that resolves when the WebTransport session is ready for use.
 * @property {WebTransportReliabilityMode} reliability Indicates whether the connection supports unreliable datagrams.
 * @property {WebTransportCongestionControl} congestionControl Congestion control preference negotiated for the session.
 * @property {number | null} anticipatedConcurrentIncomingUnidirectionalStreams
 *   Anticipated number of concurrent incoming unidirectional streams.
 * @property {number | null} anticipatedConcurrentIncomingBidirectionalStreams
 *   Anticipated number of concurrent incoming bidirectional streams.
 * @property {Headers | null} responseHeaders HTTP response headers returned by the server for the session.
 * @property {string} protocol The application-level subprotocol negotiated for the session.
 * @property {Promise<WebTransportCloseInfo>} closed Promise that resolves when the session closes.
 * @property {Promise<void>} draining Promise that resolves when the session starts draining.
 * @property {(closeInfo?: WebTransportCloseInfo) => void} close Closes the WebTransport session.
 * @property {WebTransportDatagramDuplexStream} datagrams Duplex stream interface for sending and receiving datagrams.
 * @property {CreateBidiStreamMethod} createBidirectionalStream Creates a new outgoing bidirectional stream.
 * @property {ReadableStream<WebTransportBidirectionalStream>} incomingBidirectionalStreams
 *   Readable stream of incoming bidirectional streams.
 * @property {(opts?: WebTransportSendStreamOptions) => Promise<WebTransportSendStream>} createUnidirectionalStream
 *   Creates a new outgoing unidirectional stream.
 * @property {ReadableStream<WebTransportReceiveStream>} incomingUnidirectionalStreams
 *   Readable stream of incoming unidirectional streams.
 * @property {() => WebTransportSendGroup} createSendGroup Creates a new send group for prioritizing outgoing streams.
 */

/**
 * @typedef {object} StreamControl
 * @property {(streamobj: HttpWTStream) => void} addSendStream Registers an active send stream with the session.
 * @property {(streamobj: HttpWTStream) => void} removeSendStream Unregisters a send stream from the session.
 * @property {(streamobj: HttpWTStream) => void} addReceiveStream Registers an active receive stream with the session.
 * @property {(streamobj: HttpWTStream) => void} removeReceiveStream Unregisters a receive stream from the session.
 * @property {(sendGroup: WebTransportSendGroup) => boolean} hasSendGroup
 *   Returns whether the given SendGroup belongs to this session.
 * @property {(sendGroup: WebTransportSendGroup, bytes: number) => void} addSendGroupBytesWritten
 *   Adds written byte count to the given SendGroup.
 * @property {WebTransportSessionState} state Current lifecycle state of the WebTransport session.
 */

/** @type {unique symbol} */
const konClose = Symbol('konClose');
/** @type {unique symbol} */
const konInitialError = Symbol('konInitialError');
/** @type {unique symbol} */
const kState = Symbol('kState');
/** @type {unique symbol} */
const kSetCloseHook = Symbol('kSetCloseHook');

/**
 * @implements {WebTransportSession}
 */
class WebTransportSessionImpl {
  #inner = {
    __proto__: null,

    /** @type {OnClientConnectedCallback | undefined} */
    onClientConnected: undefined,

    /** @type {NativeWebTransportSessionStreamCreator|undefined} */
    streamCreator: undefined,
    /** @type {NativeWebTransportSessionControl|undefined} */
    sessionControl: undefined,

    /** @type {undefined|StreamControl} */
    streamControl: undefined,
    /** @type {(() => void) | null | undefined} */
    closeHook: null,

    isclient: false,
    /** @type {WebTransportSessionState} */
    state: 'connecting',
    /** @type {WebTransportReliabilityMode} */
    reliability: 'pending',
    /** @type {WebTransportCongestionControl} */
    congestionControl: 'default',

    /** @type {(string | undefined)} */
    peerAddress: undefined,
    /** @type {number|undefined} */
    sendBudget: undefined,
    /** @type {(object | undefined)} */
    responseHeader: undefined,
    /** @type {Headers | null} */
    responseHeadersObj: null,
    /** @type {number | null} */
    anticipatedConcurrentIncomingUnidirectionalStreams: null,
    /** @type {number | null} */
    anticipatedConcurrentIncomingBidirectionalStreams: null,
    /** @type {(object | undefined)} */
    header: undefined,
    /** @type {(object | undefined)} */
    userData: undefined,
    /** @type {ReadableStreamType | undefined} */
    datagramsReadableType: undefined,

    /** @type {WebTransportDatagramsWritable| undefined} */
    datagramWritablePolyfilled: undefined,
    /** @type {PromiseWithResolvers<void>} */
    ready: PromiseWithResolvers(),
    /** @type {PromiseWithResolvers<WebTransportCloseInfo>} */
    closed: PromiseWithResolvers(),
    /** @type {PromiseWithResolvers<void>} */
    draining: PromiseWithResolvers(),

    /** @type {Set<HttpWTStream>} */
    sendStreams: new SafeSet(),
    /** @type {Set<HttpWTStream>} */
    receiveStreams: new SafeSet(),
    /** @type {Set<import('node:stream/web').WritableStreamDefaultController>} */
    datagramWritableControllers: new SafeSet(),

    /** @type {WebTransportDatagramDuplexStream|undefined} */
    datagrams: undefined,
    /** @type {ReadableByteStreamController | undefined} */
    incomDatagramControllerBytes: undefined,
    /** @type {ReadableStreamController<Uint8Array> | undefined} */
    incomDatagramController: undefined,
    /** @type {{ data: Uint8Array, timestamp: number }[]} */
    incomingDatagramsQueue: [],
    /** @type {PromiseWithResolvers<void> | undefined} */
    incomingDatagramsPull: undefined,
    /** @type {number | null} */
    incomingMaxAge: null,
    outgoingMaxAge: Infinity,
    incomingMaxBufferedDatagrams: 1024,
    outgoingMaxBufferedDatagrams: 1024,
    datagramStats: {
      expiredIncoming: 0,
      expiredOutgoing: 0,
      droppedIncoming: 0,
    },
    lastGetMaxDatagramSize: 0,
    /** @type {PromiseWithResolvers<WebTransportBidirectionalStream>[]} */
    promBiDi: [],
    /** @type {PromiseWithResolvers<WebTransportSendStream>[]} */
    promUniDi: [],
    /** @type {ReadableStreamDefaultController<WebTransportBidirectionalStream>|undefined} */
    incomBiDiController: undefined,
    /** @type {ReadableStreamDefaultController<WebTransportReceiveStream>|undefined} */
    incomUniDiController: undefined,
    /** @type {ReadableStream<WebTransportBidirectionalStream>|undefined} */
    incomingBidirectionalStreams: undefined,
    /** @type {ReadableStream<WebTransportReceiveStream>|undefined} */
    incomingUnidirectionalStreams: undefined,

    sendGroupNum: 1n, // 0n is reserved for no sendgroup
    /** @type {Map<bigint,WebTransportSendGroup>} */
    sendGroupIndex: new SafeMap(),
    /** @type {Map<bigint, import('./stream.js').WebTransportSendStreamStats>} */
    sendGroupStats: new SafeMap(),
    /** @type {string|undefined} */
    selectedProtocol: undefined,
  };

  /**
   * @param {object} args
   * @param {NativeWebTransportSessionStreamCreator} [args.creator]
   * @param {NativeWebTransportSessionControl} [args.control]
   * @param {OnClientConnectedCallback} [args.onClientConnected]
   * @param {object | undefined} [args.header]
   * @param {object | undefined} [args.userData]
   * @param {string | undefined} [args.peerAddress]
   * @param {ReadableStreamType} [args.datagramsReadableType]
   * @param {number | null} [args.anticipatedConcurrentIncomingUnidirectionalStreams]
   * @param {number | null} [args.anticipatedConcurrentIncomingBidirectionalStreams]
   * @param {number} args.sendBudget
   * @param {(setter: SetSessionObjCallback) => void} [args.onSessionSetter]
   */
  constructor(args) {
    const inner = this.#inner;

    if (args.control && args.creator) {
      this.#setSessionObj({
        control: args.control,
        creator: args.creator,
        isclient: false,
        sendBudget: args.sendBudget || 16 * 1024, // 16 KB
      });
    } else if (args.onSessionSetter) {
      args.onSessionSetter((obj) => this.#setSessionObj(obj));
    }
    inner.onClientConnected = args.onClientConnected;

    /** @type {(object | null | undefined)} */
    inner.header = args.header;
    /** @type {(object | null | undefined)} */
    inner.userData = args.userData;

    /** @type {(string | undefined)} */
    inner.peerAddress = args.peerAddress;

    inner.datagramsReadableType = args.datagramsReadableType;
    if (args.anticipatedConcurrentIncomingUnidirectionalStreams !== undefined) {
      this.anticipatedConcurrentIncomingUnidirectionalStreams =
        args.anticipatedConcurrentIncomingUnidirectionalStreams;
    }
    if (args.anticipatedConcurrentIncomingBidirectionalStreams !== undefined) {
      this.anticipatedConcurrentIncomingBidirectionalStreams =
        args.anticipatedConcurrentIncomingBidirectionalStreams;
    }

    /** @type {ReadableStream<WebTransportBidirectionalStream>} */
    // @ts-ignore
    inner.incomingBidirectionalStreams = new ReadableStream({
      /** @param {ReadableStreamDefaultController<WebTransportBidirectionalStream>} controller */
      start: (controller) => {
        inner.incomBiDiController = controller;
      },
      cancel: () => {
        delete inner.incomBiDiController;
      },
    });
    /** @type {ReadableStream<WebTransportReceiveStream>} */
    // @ts-ignore
    inner.incomingUnidirectionalStreams = new ReadableStream({
      /** @param {ReadableStreamDefaultController<WebTransportReceiveStream>} controller */
      start: (controller) => {
        inner.incomUniDiController = controller;
      },
      cancel: () => {
        delete inner.incomUniDiController;
      },
    });

    const readableopts = {
      start: (
        /** @type {ReadableByteStreamController | ReadableStreamController<Uint8Array>} */ controller,
      ) => {
        if (inner.datagramsReadableType === 'bytes') {
          inner.incomDatagramControllerBytes =
          /** @type {ReadableByteStreamController} */ (controller);
        } else {
          inner.incomDatagramController =
          /** @type {ReadableStreamController<Uint8Array>} */ (controller);
        }
      },
      pull: () => {
        this.#pruneExpiredIncomingDatagrams();
        const entry = ArrayPrototypeShift(inner.incomingDatagramsQueue);
        if (entry) {
          this.#deliverIncomingDatagram(entry.data);
          return;
        }
        if (inner.state === 'closed' || inner.state === 'failed') {
          return;
        }
        const pull = PromiseWithResolvers();
        inner.incomingDatagramsPull = pull;
        return pull.promise;
      },
      cancel: () => {
        inner.incomingDatagramsQueue.length = 0;
        if (inner.incomingDatagramsPull) {
          inner.incomingDatagramsPull.resolve();
          inner.incomingDatagramsPull = undefined;
        }
        if (inner.incomDatagramControllerBytes)
          delete inner.incomDatagramControllerBytes;
        if (inner.incomDatagramController) delete inner.incomDatagramController;
      },
      /** @type {undefined | 'bytes'} */
      type: undefined,
    };
    if (inner.datagramsReadableType === 'bytes') {
      readableopts.type = 'bytes';
    }
    if (!canByteStream) {
      // @ts-ignore
      delete readableopts.type;
    }
    function getMaxDatagramSize() {
      inner.lastGetMaxDatagramSize = Number(
        inner.streamCreator?.connection?.remoteTransportParams
          ?.maxDatagramFrameSize || inner.lastGetMaxDatagramSize,
      );
      return inner.lastGetMaxDatagramSize;
    };
    inner.datagrams = {
      /** @type {ReadableStream<Uint8Array>} */
      // @ts-ignore
      readable: new ReadableStream(readableopts),
      /**
       *  @param {WebTransportSendOptions|undefined} [options]
       *  @returns {WebTransportDatagramsWritable}
       */
      createWritable: (options) => {
        validateDictionary(options, 'options');
        let sendGroup = options?.sendGroup ?? null;
        if (sendGroup !== null && !this.#hasSendGroup(sendGroup)) {
          throw new ERR_INVALID_ARG_VALUE(
            'sendGroup',
            sendGroup,
            'does not belong to this WebTransport session',
          );
        }
        if (inner.state === 'closed' || inner.state === 'failed') {
          throw new DOMException(
            'Session is failed or closed',
            'InvalidStateError',
          );
        }
        let sendOrder = options?.sendOrder ?? 0;
        /** @type {import('node:stream/web').WritableStreamDefaultController | undefined} */
        let writableController;
        /** @type {WebTransportDatagramsWritable} */
        // @ts-expect-error some props are initially missing
        const retWritable = new WritableStream({
          start: (controller) => {
            writableController = controller;
            inner.datagramWritableControllers.add(controller);
          },

          write: async (chunk, controller) => {
            if (inner.state === 'closed' || inner.state === 'failed') {
              throw new DOMException('Session is closed', 'InvalidStateError');
            }
            let bytes;
            if (chunk instanceof ArrayBuffer) {
              bytes = new Uint8Array(chunk);
            } else if (ArrayBufferIsView(chunk)) {
              if (chunk instanceof Uint8Array) {
                bytes = chunk;
              } else if (chunk instanceof DataView) {
                bytes = new Uint8Array(
                  DataViewPrototypeGetBuffer(chunk),
                  DataViewPrototypeGetByteOffset(chunk),
                  DataViewPrototypeGetByteLength(chunk),
                );
              } else {
                bytes = new Uint8Array(
                  TypedArrayPrototypeGetBuffer(chunk),
                  TypedArrayPrototypeGetByteOffset(chunk),
                  TypedArrayPrototypeGetByteLength(chunk),
                );
              }
            } else {
              throw new ERR_INVALID_ARG_TYPE('chunk', 'BufferSource', chunk);
            }
            const bytesLen = TypedArrayPrototypeGetByteLength(bytes);
            if (bytesLen > getMaxDatagramSize()) {
              return;
            }
            try {
              if (inner.streamCreator && 'settings' in inner.streamCreator) {
                // Workaround to be removed
                const sessionId = (inner.sessionControl?.id ?? 0n) / 4n; // quarter stream id
                const byteLengthSessId = lengthVarInt(sessionId);
                // In case, node js changes handling of datagrams we can remove the varint stuff
                const toSend = new Uint8Array(bytesLen + byteLengthSessId);
                writeVarInt(
                  {
                    offset: 0,
                    buffer: [toSend],
                    size: byteLengthSessId,
                    curBuf: 0,
                    curBufOffset: 0,
                  },
                  sessionId,
                );

                const dest = new Uint8Array(
                  TypedArrayPrototypeGetBuffer(toSend),
                  byteLengthSessId,
                );
                TypedArrayPrototypeSet(dest, bytes); // copy over
                await inner.streamCreator.sendDatagram(toSend);
                return;
              }
              await inner.sessionControl?.sendDatagram(bytes);
            } catch (err) {
              const mappedErr = mapTransportError(err, {
                state: /** @type {WebTransportSessionState} */ (inner.state),
                closedMessage: 'Session is closed',
                fallbackMessage: 'Failed to send datagram',
                fallback: 'session',
              });
              throw mappedErr;
            }
          },
          close: () => {
            if (writableController) {
              inner.datagramWritableControllers.delete(writableController);
            }
          },
          abort: () => {
            if (writableController) {
              inner.datagramWritableControllers.delete(writableController);
            }
          },
        });
        ObjectDefineProperties(retWritable, {
          sendOrder: {
            __proto__: null,
            get: () => {
              return sendOrder;
            },
            /**
             * @param {number} value
             */
            set: (value) => {
              sendOrder = value;
            },
          },
          sendGroup: {
            __proto__: null,
            get: () => {
              return sendGroup;
            },
            /**
             * @param {WebTransportSendGroup | null} value
             */
            set: (value) => {
              if (value !== null && !this.#hasSendGroup(value)) {
                throw new DOMException(
                  'sendGroup does not belong to this WebTransport session',
                  'InvalidStateError',
                );
              }
              if (value !== sendGroup) {
                sendGroup = value;
              }
            },
          },
        });
        return retWritable;
      },
      // @ts-ignore
      get writable() {
        if (!inner.datagramWritablePolyfilled) {
          console.warn('datagrams.writable is deprecated');
        }
        return (inner.datagramWritablePolyfilled ||= this.createWritable());
      },
      get maxDatagramSize() {
        // @ts-ignore
        return getMaxDatagramSize();
      },
      get incomingMaxAge() {
        return inner.incomingMaxAge;
      },
      /** @param {number | null} value */
      set incomingMaxAge(value) {
        if (value === null || value === undefined) {
          inner.incomingMaxAge = null;
          return;
        }
        const num = Number(value);
        validateNumber(num, 'incomingMaxAge', 0);
        inner.incomingMaxAge = num === 0 ? null : num;
      },
      get outgoingMaxAge() {
        return inner.outgoingMaxAge;
      },
      /** @param {number} value */
      set outgoingMaxAge(value) {
        const num = Number(value);
        if (NumberIsNaN(num) || num <= 0) {
          throw new ERR_OUT_OF_RANGE('outgoingMaxAge', '> 0', num);
        }
        inner.outgoingMaxAge = num;
      },
      get incomingMaxBufferedDatagrams() {
        return inner.incomingMaxBufferedDatagrams;
      },
      /** @param {number} value */
      set incomingMaxBufferedDatagrams(value) {
        const num = MathTrunc(Number(value));
        inner.incomingMaxBufferedDatagrams =
          NumberIsNaN(num) || num < 1 ? 1 : MathMin(num, 4294967295);
      },
      get outgoingMaxBufferedDatagrams() {
        return inner.outgoingMaxBufferedDatagrams;
      },
      /** @param {number} value */
      set outgoingMaxBufferedDatagrams(value) {
        const num = MathTrunc(Number(value));
        inner.outgoingMaxBufferedDatagrams =
          NumberIsNaN(num) || num < 1 ? 1 : MathMin(num, 4294967295);
      },
    };
  }

  /**
   * @param {{ code: number, reason: string }} arg
   */
  #closeInt({ code, reason }) {
    const inner = this.#inner;
    if (!inner.sessionControl || !inner.streamCreator)
      throw new ERR_INVALID_STATE('Neither sessionControl nor streamCreator set');
    const creator = inner.streamCreator;
    // FIXME should be inner
    inner.sessionControl.closeWebtransportSessionStream(code, reason);
    PromisePrototypeThen(
      PromisePrototypeThen(inner.sessionControl.closed, () => {
        // A server can have multiple wt sessions
        if (inner.isclient) creator.close({ code, reason });
      }),
      undefined,
      () => {
        // A server can have multiple wt sessions
        if (inner.isclient) creator.close({ code, reason });
      },
    );
  }

  /**
   * @param {object} args
   * @param {NativeWebTransportSessionControl} args.control
   * @param {NativeWebTransportSessionStreamCreator} args.creator
   * @param {boolean} [args.reliable]
   * @param {object} [args.responseHeader]
   * @param {boolean} args.isclient
   * @param {number} args.sendBudget
   */
  #setSessionObj({
    reliable,
    responseHeader,
    control,
    creator,
    isclient,
    sendBudget,
  }) {
    const inner = this.#inner;
    inner.isclient = isclient;
    if (creator && control) {
      inner.streamCreator = creator;
      inner.sessionControl = control;
      inner.sendBudget = sendBudget;
      if (typeof reliable !== 'undefined') {
        inner.reliability = reliable ? 'reliable-only' : 'supports-unreliable';
      }
      if (typeof responseHeader !== 'undefined') {
        inner.responseHeader = responseHeader;
        inner.responseHeadersObj = null;
      }
      // FIX ME
      /* if (this.objint.sendInitialParameters) {
        this.objint.sendInitialParameters()
      } */
      // install various handlers
      const session = this;

      creator.onerror = () => {
        if (inner.state === 'connecting') {
          inner.onClientConnected?.({
            success: false,
          });
        }
      };
      creator.ongoaway = () => {
        if (inner.state === 'closed' || inner.state === 'failed') return; // No sense to drain with no connection
        inner.draining.resolve(undefined);
        inner.state = 'draining';
      };
      creator.onstream = (stream) => {
        stream.onheaders = () => {
          // Well we do not support this kind of response
          // actually it should not happen on client side
          // currently it is not supported the other way round either, if we have already a session
          stream.destroy({
            reason:
              'Additional non wt streams, either initiated by server are ' +
              'unsupported, or for a second session client side are unsupported',
          });
        };
        stream.onsessionid = (sessionid) => {
          // deinstall handlers
          stream.onheaders = undefined;
          stream.onsessionid = undefined;
          if (sessionid === control.id) {
            try {
              setTimeout(() => {
                session.#onStream({
                  bidirectional: stream.direction !== 'uni',
                  incoming: true,
                  stream: stream,
                  sendGroupId: stream.sendGroupId ?? 0n,
                  sendOrder: stream.sendOrder ?? 0,
                });
              }, 0);
            } catch (error) {
              log('Error receiving wt stream:', error);
            }
          } else {
            stream.destroy({
              reason: 'Only one session is supported',
            });
          }
        };
      };

      /**
       * @param {number} code
       * @param {string|undefined} reason
       */
      control.onwtsessionclose = (code, reason) => {
        if (!(inner.state === 'failed' || inner.state === 'closed')) {
          session[konClose]({
            errorcode: code,
            error: reason ?? '',
          });
        }
      };
      // @ts-ignore
      if (control !== creator)
        control.onerror = () => {
          if (inner.state === 'connecting' && inner.onClientConnected) {
            inner.onClientConnected({
              success: false,
            });
          } else {
            session.#closeInt?.({
              code: 0,
              reason: 'Session stream error',
            });
          }
        };

      if ('settings' in creator) {
        /**
         * @param {Uint8Array} datagram
         */
        creator.ondatagram = (datagram) => {
          if ('settings' in creator) {
            // Detect a QuicSession for the workaround
            // This is a workaround and will be soon removed
            const datagramLen = TypedArrayPrototypeGetByteLength(datagram);
            const buffer = {
              offset: 0,
              buffer: [datagram],
              size: datagramLen,
              curBuf: 0,
              curBufOffset: 0,
            };
            const sessionId = readVarInt(buffer);
            if (control.id === null || sessionId !== control.id / 4n) return;
            session.#onDatagramReceived(
              new Uint8Array(
                TypedArrayPrototypeGetBuffer(datagram),
                buffer.offset + TypedArrayPrototypeGetByteOffset(datagram),
                datagramLen - buffer.offset,
              ),
            );
            return;
          }
          // This is the code, that should be kept, or onDatagramReceived should be copied to here
          session.#onDatagramReceived(new Uint8Array(datagram));
        };
      } else {
        /**
         * @param {Uint8Array} datagram
         */
        control.ondatagram = (datagram) => {
          session.#onDatagramReceived(new Uint8Array(datagram));
        };
      }
      if (inner.state === 'connecting') {
        const markConnected = () => {
          if (inner.state !== 'connecting') return;
          inner.state = 'connected';
          setTimeout(() => {
            // Maybe do sth to prevent two times calling ready
            inner.ready.resolve();
          }, 0);
        };
        PromisePrototypeThen(
          control.opened,
          markConnected,
          (/** @type {any} */ err) => {
            if (inner.state === 'connecting') {
              this.#cleanup(err);
            }
          },
        );
      }
    } else {
      throw new ERR_INVALID_STATE('Insufficient paramaeters to setSessionObj');
    }
  }

  get protocol() {
    const inner = this.#inner;
    if (typeof inner.selectedProtocol === 'undefined') {
      // @ts-ignore
      if (inner.responseHeader?.['wt-protocol']) {
        const match = RegExpPrototypeExec(
          /\s*"([^"]+)"\s*/,
          // @ts-ignore
          inner.responseHeader['wt-protocol'],
        );
        if (match) {
          inner.selectedProtocol = match[1];
        } else {
          inner.selectedProtocol = '';
        }
      }
    }
    if (typeof inner.selectedProtocol === 'undefined') return '';
    return inner.selectedProtocol;
  }

  /**
   * @returns {Promise<WebTransportConnectionStats>}
   */
  async getStats() {
    const inner = this.#inner;
    if (inner.state === 'failed') {
      throw new DOMException('Session is failed', 'InvalidStateError');
    }
    if (inner.state === 'connecting') {
      await PromisePrototypeThen(inner.ready.promise, undefined, () => {});
      if (/** @type {WebTransportSessionState} */ (inner.state) === 'failed') {
        throw new DOMException('Session is failed', 'InvalidStateError');
      }
    }
    const stats = inner.streamCreator?.stats;
    return /** @type {WebTransportConnectionStats} */ ({
      __proto__: null,
      datagrams: {
        expiredIncoming: inner.datagramStats.expiredIncoming,
        expiredOutgoing: inner.datagramStats.expiredOutgoing,
        droppedIncoming: inner.datagramStats.droppedIncoming,
        lostOutgoing: Number(stats?.datagramsLost || 0),
      },
      // non Datagram
      minRtt: Number(stats?.minRtt || 0),
      smoothedRtt: Number(stats?.smoothedRtt || 0),
      rttVariation: Number(stats?.rttVar || 0),
      estimatedSendRate: null,
      bytesSent: Number(stats?.bytesSent || 0),
      bytesReceived: Number(stats?.bytesReceived || 0),
      atSendCapacity: false,
    });
  }

  /**
   * @param {WebTransportSendGroup} sendGroup
   * @returns {boolean}
   */
  #hasSendGroup(sendGroup) {
    // @ts-ignore kSendGroupId is internal
    const id = sendGroup?.[kSendGroupId];
    return (
      typeof id === 'bigint' && this.#inner.sendGroupIndex.get(id) === sendGroup
    );
  }

  /**
   * Exports keying material from the underlying TLS connection bound to this session.
   * @param {BufferSource} label
   * @param {BufferSource} context
   * @param {number} outputLength
   * @returns {Promise<Uint8Array>}
   */
  async exportKeyingMaterial(label, context, outputLength) {
    const inner = this.#inner;
    const labelBytes = copyBufferSource(label, 'label');
    const labelLen = TypedArrayPrototypeGetByteLength(labelBytes);
    if (labelLen > 255) {
      throw new ERR_OUT_OF_RANGE('label.byteLength', '<= 255', labelLen);
    }
    const contextBytes = copyBufferSource(context, 'context');
    const contextLen = TypedArrayPrototypeGetByteLength(contextBytes);
    if (contextLen > 255) {
      throw new ERR_OUT_OF_RANGE('context.byteLength', '<= 255', contextLen);
    }
    const len = Number(outputLength);
    validateInteger(len, 'outputLength', 1, 4096);
    if (inner.state === 'closed' || inner.state === 'failed') {
      throw new DOMException('Session is closed or failed', 'InvalidStateError');
    }
    if (inner.state === 'connecting') {
      await PromisePrototypeThen(inner.ready.promise, undefined, () => {});
    }
    const state = /** @type {WebTransportSessionState} */ (inner.state);
    if (state === 'closed' || state === 'failed') {
      throw new DOMException('Session is closed or failed', 'InvalidStateError');
    }
    const connection = inner.streamCreator?.connection;
    const sessionId = inner.sessionControl?.id ?? connection?.streamId ?? null;
    if (
      typeof connection?.exportKeyingMaterial !== 'function' ||
      typeof sessionId !== 'bigint'
    ) {
      throw new DOMException(
        'exportKeyingMaterial is not supported by this transport',
        'NotSupportedError',
      );
    }
    const wtContext = new Uint8Array(8 + 1 + labelLen + 1 + contextLen);
    const view = new DataView(TypedArrayPrototypeGetBuffer(wtContext));
    DataViewPrototypeSetBigUint64(view, 0, sessionId, false);
    wtContext[8] = labelLen;
    TypedArrayPrototypeSet(wtContext, labelBytes, 9);
    wtContext[9 + labelLen] = contextLen;
    TypedArrayPrototypeSet(wtContext, contextBytes, 10 + labelLen);
    const res = await connection.exportKeyingMaterial(
      len,
      'EXPORTER-WebTransport',
      wtContext,
    );
    const afterState = /** @type {WebTransportSessionState} */ (inner.state);
    if (afterState === 'closed' || afterState === 'failed') {
      throw new DOMException('Session is closed or failed', 'InvalidStateError');
    }
    if (!res) {
      throw new DOMException(
        'exportKeyingMaterial is not supported by this transport',
        'NotSupportedError',
      );
    }
    return res instanceof Uint8Array ? res : new Uint8Array(res);
  }

  /**
   * @type {StreamControl}
   */
  get #streamControl() {
    const inner = this.#inner;

    if (inner.streamControl) return inner.streamControl;

    /**
     * @param {HttpWTStream} streamobj
     */
    function addSendStream(streamobj) {
      inner.sendStreams.add(streamobj);
    }

    /**
     * @param {HttpWTStream} streamobj
     */
    function removeSendStream(streamobj) {
      inner.sendStreams.delete(streamobj);
    }

    /**
     * @param {HttpWTStream} streamobj
     */
    function addReceiveStream(streamobj) {
      inner.receiveStreams.add(streamobj);
    }

    /**
     * @param {HttpWTStream} streamobj
     */
    function removeReceiveStream(streamobj) {
      inner.receiveStreams.delete(streamobj);
    }

    /**
     * @param {WebTransportSendGroup} sendGroup
     * @returns {boolean}
     */
    const hasSendGroup = (sendGroup) => {
      return this.#hasSendGroup(sendGroup);
    };

    /**
     * @param {WebTransportSendGroup} sendGroup
     * @param {number} bytes
     */
    const addSendGroupBytesWritten = (sendGroup, bytes) => {
      // @ts-ignore kSendGroupId is internal
      const id = sendGroup?.[kSendGroupId];
      const stats = typeof id === 'bigint' ? inner.sendGroupStats.get(id) : null;
      if (stats) {
        stats.bytesWritten += bytes;
      }
    };

    const streamControl = (inner.streamControl = {
      addSendStream,
      removeSendStream,
      addReceiveStream,
      removeReceiveStream,
      hasSendGroup,
      addSendGroupBytesWritten,
      get state() {
        return inner.state;
      },
    });

    return streamControl;
  }

  /**
   * Validates sendGroup and ensures the session is ready to create outgoing streams.
   * @param {WebTransportSendGroup | null} sendGroup
   */
  async #ensureCanCreateStream(sendGroup) {
    const inner = this.#inner;
    if (sendGroup !== null && !this.#hasSendGroup(sendGroup)) {
      throw new ERR_INVALID_ARG_VALUE(
        'sendGroup',
        sendGroup,
        'does not belong to this WebTransport session',
      );
    }
    if (inner.state === 'closed' || inner.state === 'failed') {
      throw new DOMException(
        'Session is failed or closed and can not open streams',
        'InvalidStateError',
      );
    }
    if (
      inner.state === 'connecting' &&
      (!inner.sessionControl || !inner.streamCreator)
    ) {
      await PromisePrototypeThen(inner.ready.promise, undefined, () => {});
    }
    const state = /** @type {WebTransportSessionState} */ (inner.state);
    if (state === 'closed' || state === 'failed') {
      throw new DOMException(
        'Session is failed or closed and can not open streams',
        'InvalidStateError',
      );
    }
    if (!inner.sessionControl || !inner.streamCreator) {
      throw new DOMException(
        'Session control or stream creator is not initialized',
        'InvalidStateError',
      );
    }
  }

  /**
   * @param {any} err
   * @param {boolean} waitUntilAvailable
   * @returns {Error}
   */
  #mapStreamCreationError(err, waitUntilAvailable) {
    const mapped = mapTransportError(err, {
      state: this.#inner.state,
      closedMessage: 'Session is failed or closed and can not open streams',
    });
    if (mapped === err && !waitUntilAvailable && isStreamLimitError(err)) {
      return createDOMException(
        'Stream limit exceeded',
        'QuotaExceededError',
        err,
      );
    }
    return mapped;
  }

  /**
   * @param {WebTransportSendStreamOptions} [opts]
   * @returns {Promise<WebTransportBidirectionalStream>}
   */
  async createBidirectionalStream(opts) {
    validateDictionary(opts, 'options');
    const inner = this.#inner;
    const sendGroup = opts?.sendGroup ?? null;
    await this.#ensureCanCreateStream(sendGroup);

    const sendOrder = opts?.sendOrder || 0;
    let stream;
    try {
      stream = /** @type {NativeWebTransportSessionStreamCreator} */ (
        inner.streamCreator
      ).createBidirectionalStream({
        incremental: true,
        waitUntilAvailable: opts?.waitUntilAvailable || false,
        budget: inner.sendBudget || 0,
        // @ts-ignore
        sendGroupId: sendGroup?.[kSendGroupId] || 0n,
        sendOrder: sendOrder ?? 0,
        webtransportSession: /** @type {NativeWebTransportSessionControl} */ (
          inner.sessionControl
        ), /* that is the session stream */
      });
      if (stream.pending) {
        await stream.opened;
      }
    } catch (err) {
      throw this.#mapStreamCreationError(err, Boolean(opts?.waitUntilAvailable));
    }
    if (
      /** @type {WebTransportSessionState} */ (inner.state) === 'closed' ||
      /** @type {WebTransportSessionState} */ (inner.state) === 'failed'
    ) {
      throw new DOMException(
        'Session is failed or closed and can not open streams',
        'InvalidStateError',
      );
    }

    /** @type {NativeWebTransportStream} */
    const newstream = stream;
    const strobj = new HttpWTStream({
      object: newstream,
      parentobj: this.#streamControl,
      bidirectional: true,
      incoming: false,
      sendGroup,
      sendOrder: sendOrder,
    });
    return strobj;
  }

  /**
   * @param {WebTransportSendStreamOptions} [opts]
   * @returns {Promise<WebTransportSendStream>}
   */
  async createUnidirectionalStream(opts) {
    validateDictionary(opts, 'options');
    const inner = this.#inner;
    const sendGroup = opts?.sendGroup ?? null;
    await this.#ensureCanCreateStream(sendGroup);

    const sendOrder = opts?.sendOrder || 0;
    let stream;
    try {
      stream = /** @type {NativeWebTransportSessionStreamCreator} */ (
        inner.streamCreator
      ).createUnidirectionalStream({
        incremental: true,
        waitUntilAvailable: opts?.waitUntilAvailable || false,
        budget: inner.sendBudget || 0,
        // @ts-ignore
        sendGroupId: sendGroup?.[kSendGroupId] || 0n,
        sendOrder: sendOrder ?? 0,
        webtransportSession: /** @type {NativeWebTransportSessionControl} */ (
          inner.sessionControl
        ), /* that is the session stream */
      });
      if (stream.pending) {
        await stream.opened;
      }
    } catch (err) {
      throw this.#mapStreamCreationError(err, Boolean(opts?.waitUntilAvailable));
    }
    if (
      /** @type {WebTransportSessionState} */ (inner.state) === 'closed' ||
      /** @type {WebTransportSessionState} */ (inner.state) === 'failed'
    ) {
      throw new DOMException(
        'Session is failed or closed and can not open streams',
        'InvalidStateError',
      );
    }

    /** @type {NativeWebTransportStream} */
    const newstream = stream;
    const strobj = new HttpWTStream({
      object: newstream,
      parentobj: this.#streamControl,
      bidirectional: false,
      incoming: false,
      sendGroup,
      sendOrder: sendOrder,
    });
    return strobj.writable;
  }

  /**
   * @param {WebTransportCloseInfo} [closeInfo]
   * @returns {void}
   */
  close(closeInfo) {
    validateDictionary(closeInfo, 'closeInfo');
    const inner = this.#inner;
    log('closeinfo', closeInfo);
    if (inner.state === 'closed' || inner.state === 'failed') return;
    if (inner.state === 'connecting') {
      const error = lazyWebTransportException('Session closed while connecting', {
        source: 'session',
      });
      this.#cleanup(error);
      return;
    }
    const code = closeInfo?.closeCode ?? 0;
    const reason = truncateUtf8(closeInfo?.reason ?? '', 1024);
    this.#closeInt?.({ code, reason });
    this.#cleanup(new DOMException('Session closed', 'AbortError'), {
      closeCode: code,
      reason,
    });
  }

  /**
   * @returns {WebTransportSendGroup}
   */
  createSendGroup() {
    const inner = this.#inner;
    if (inner.state === 'closed' || inner.state === 'failed')
      throw new DOMException('Session is failed or closed', 'InvalidStateError');
    const sendGroupId = inner.sendGroupNum++;
    const stats = {
      bytesWritten: 0,
      bytesSent: 0,
      bytesAcknowledged: 0,
    };
    inner.sendGroupStats.set(sendGroupId, stats);
    const sendGroup = {
      [kSendGroupId]: sendGroupId,
      getStats: async () => {
        return {
          __proto__: null,
          bytesWritten: stats.bytesWritten,
          bytesSent: stats.bytesSent,
          bytesAcknowledged: stats.bytesAcknowledged,
        };
      },
    };
    inner.sendGroupIndex.set(sendGroupId, sendGroup);
    return sendGroup;
  }

  /**
   * @param {Error} error
   * @param {WebTransportCloseInfo} [closeInfo]
   */
  #cleanup(error, closeInfo) {
    const inner = this.#inner;
    if (inner.sessionControl) delete inner.sessionControl;
    if (inner.streamCreator) delete inner.streamCreator;

    inner.state = closeInfo ? 'closed' : 'failed';

    for (let i = 0; i < inner.promBiDi.length; i++) {
      inner.promBiDi[i].reject(error);
    }
    for (let i = 0; i < inner.promUniDi.length; i++) {
      inner.promUniDi[i].reject(error);
    }
    inner.promBiDi = [];
    inner.promUniDi = [];

    inner.sendStreams.forEach((stream) =>
      stream[kErrorSendStream](/** @type {WebTransportError} */ (error)),
    );
    inner.receiveStreams.forEach((ele) =>
      ele[kErrorReceiveStream](/** @type {WebTransportError} */ (error)),
    );
    inner.sendStreams.clear();
    inner.receiveStreams.clear();

    inner.datagramWritableControllers.forEach((controller) =>
      controller.error(error),
    );
    inner.datagramWritableControllers.clear();

    inner.incomingDatagramsQueue.length = 0;
    if (inner.incomingDatagramsPull) {
      inner.incomingDatagramsPull.resolve();
      inner.incomingDatagramsPull = undefined;
    }

    if (closeInfo) {
      inner.closed.resolve({
        closeCode: closeInfo.closeCode ?? 0,
        reason: closeInfo.reason ?? '',
      });
      inner.incomBiDiController?.close();
      delete inner.incomBiDiController;
      inner.incomUniDiController?.close();
      delete inner.incomUniDiController;
      inner.incomDatagramController?.close();
      delete inner.incomDatagramController;
      inner.incomDatagramControllerBytes?.close();
      delete inner.incomDatagramControllerBytes;
    } else {
      PromisePrototypeThen(inner.ready.promise, undefined, () => {});
      PromisePrototypeThen(inner.closed.promise, undefined, () => {});
      inner.ready.reject(error);
      inner.closed.reject(error);
      inner.incomBiDiController?.error(error);
      delete inner.incomBiDiController;
      inner.incomUniDiController?.error(error);
      delete inner.incomUniDiController;
      inner.incomDatagramController?.error(error);
      delete inner.incomDatagramController;
      inner.incomDatagramControllerBytes?.error(error);
      delete inner.incomDatagramControllerBytes;
    }

    if (inner.closeHook) {
      inner.closeHook();
      delete inner.closeHook;
    }
  }

  /**
   * @param {SessionCloseEvent} args
   */
  [konClose](args) {
    const inner = this.#inner;
    if (inner.state === 'closed' || inner.state === 'failed') return;

    if (inner.state !== 'connected' && inner.state !== 'draining') {
      log.error(
        'session was closed before state was "connected" - it was "%s"',
        inner.state,
      );
      // Closed before connected
      const error = lazyWebTransportException('Opening handshake failed.', {
        source: 'session',
      });
      this.#cleanup(error);
      return;
    }

    log('onClose');
    const wtError = lazyWebTransportException(
      `Session closed (on process ${pid}) with code ` +
        args.errorcode +
        ' and reason ' +
        args.error,
      { source: 'session' },
    );
    this.#cleanup(wtError, {
      closeCode: args.errorcode,
      reason: args.error ? args.error : '',
    });
  }

  /** @param {WebTransportError} error */
  [konInitialError](error) {
    this.#cleanup(error);
  }

  /**
   * @param {{
   *   stream: NativeWebTransportStream,
   *   bidirectional: boolean,
   *   incoming: true,
   *   sendGroupId?: bigint,
   *   sendOrder: number
   * }} args
   */
  #onStream(args) {
    const inner = this.#inner;
    if (inner.state === 'closed' || inner.state === 'failed') {
      log('received stream after session closing');
      if (args.bidirectional || args.incoming) args.stream.stopSending(0);
      if (args.bidirectional || !args.incoming) args.stream.resetStream(0);
      return;
    }

    const strobj = new HttpWTStream({
      object: args.stream,
      parentobj: this.#streamControl,
      bidirectional: args.bidirectional,
      incoming: args.incoming,
      sendGroup: inner.sendGroupIndex.get(args.sendGroupId || 0n),
      sendOrder: args.sendOrder,
    });
    if (args.incoming) {
      if (args.bidirectional) {
        inner.incomBiDiController?.enqueue(strobj);
      } else {
        inner.incomUniDiController?.enqueue(strobj.readable);
      }
    } else if (args.bidirectional) {
      if (inner.promBiDi.length === 0)
        throw new ERR_INVALID_STATE('Got bidirectional stream without asking for it');
      const curres = ArrayPrototypeShift(inner.promBiDi)?.resolve;

      if (
        curres != null &&
          strobj.readable != null &&
          strobj.writable != null
      ) {
        curres({
          readable: strobj.readable,
          writable: strobj.writable,
        });
      }
    } else {
      if (inner.promUniDi.length === 0)
        throw new ERR_INVALID_STATE('Got unidirectional stream without asking for it');
      const curres = ArrayPrototypeShift(inner.promUniDi)?.resolve;

      if (curres != null && strobj.writable != null) {
        curres(strobj.writable);
      }
    }
  }

  #pruneExpiredIncomingDatagrams() {
    const inner = this.#inner;
    const maxAge = inner.incomingMaxAge;
    if (maxAge === null) return;
    const now = performance.now();
    while (
      inner.incomingDatagramsQueue.length > 0 &&
      now - inner.incomingDatagramsQueue[0].timestamp > maxAge
    ) {
      ArrayPrototypeShift(inner.incomingDatagramsQueue);
      inner.datagramStats.expiredIncoming++;
    }
  }

  /**
   * @param {Uint8Array} datagram
   */
  #deliverIncomingDatagram(datagram) {
    const inner = this.#inner;
    if (inner.incomDatagramControllerBytes?.byobRequest) {
      const byob = inner.incomDatagramControllerBytes?.byobRequest;
      const view = byob?.view;
      if (
        !(
          view instanceof Uint8Array ||
          view instanceof Int8Array ||
          view instanceof Uint8ClampedArray
        )
      ) {
        inner.incomDatagramControllerBytes.error(
          new ERR_INVALID_ARG_VALUE('view', view, 'BYOB view must have element size of 1'),
        );
        return;
      }
      const datagramLen = TypedArrayPrototypeGetByteLength(datagram);
      if (TypedArrayPrototypeGetByteLength(view) < datagramLen) {
        inner.incomDatagramControllerBytes.error(
          new ERR_OUT_OF_RANGE(
            'view.byteLength',
            `>= ${datagramLen}`,
            TypedArrayPrototypeGetByteLength(view),
          ),
        );
        return;
      }
      const destview = new Uint8Array(
        TypedArrayPrototypeGetBuffer(view),
        TypedArrayPrototypeGetByteOffset(view),
        datagramLen,
      );
      TypedArrayPrototypeSet(destview, datagram);
      byob.respond(datagramLen);
    } else {
      // Only one of them is set
      inner.incomDatagramController?.enqueue(new Uint8Array(datagram));
      inner.incomDatagramControllerBytes?.enqueue(new Uint8Array(datagram));
    }
  }

  /**
   * @param {Uint8Array} datagram
   */
  #onDatagramReceived(datagram) {
    const inner = this.#inner;
    log('datagram received', datagram);
    if (inner.state === 'closed' || inner.state === 'failed') {
      log('datagram dropped, session in wrong state');
      return;
    }
    // Streams spec says zero length chunk on byob stream is illegal
    if (
      TypedArrayPrototypeGetByteLength(datagram) === 0 &&
      inner.datagramsReadableType === 'bytes'
    ) {
      log('zerolength datagram dropped for a byte stream');
      return;
    }
    this.#pruneExpiredIncomingDatagrams();
    if (inner.incomingDatagramsPull) {
      const pull = inner.incomingDatagramsPull;
      inner.incomingDatagramsPull = undefined;
      this.#deliverIncomingDatagram(datagram);
      pull.resolve();
      return;
    }
    ArrayPrototypePush(inner.incomingDatagramsQueue, {
      data: new Uint8Array(datagram),
      timestamp: performance.now(),
    });
    while (
      inner.incomingDatagramsQueue.length > inner.incomingMaxBufferedDatagrams
    ) {
      ArrayPrototypeShift(inner.incomingDatagramsQueue);
      inner.datagramStats.droppedIncoming++;
    }
  }

  get peerAddress() {
    return this.#inner.peerAddress;
  }

  get congestionControl() {
    return this.#inner.congestionControl ?? 'default';
  }

  get reliability() {
    return this.#inner.reliability;
  }

  /** @returns {Headers | null} */
  get responseHeaders() {
    const inner = this.#inner;
    if (!inner.responseHeader) return null;
    if (!inner.responseHeadersObj) {
      const headers = new Headers();
      const entries = ObjectEntries(inner.responseHeader);
      for (let i = 0; i < entries.length; i++) {
        const key = entries[i][0];
        const value = entries[i][1];
        if (StringPrototypeStartsWith(key, ':')) continue;
        try {
          if (ArrayIsArray(value)) {
            for (let j = 0; j < value.length; j++) {
              headers.append(key, String(value[j]));
            }
          } else if (value !== undefined) {
            headers.append(key, String(value));
          }
        } catch {
          // Ignore non-Fetch-compatible header names
        }
      }
      inner.responseHeadersObj = headers;
    }
    return inner.responseHeadersObj;
  }

  /** @returns {number | null} */
  get anticipatedConcurrentIncomingUnidirectionalStreams() {
    return this.#inner.anticipatedConcurrentIncomingUnidirectionalStreams;
  }

  /** @param {number | null} value */
  set anticipatedConcurrentIncomingUnidirectionalStreams(value) {
    if (value === null || value === undefined) {
      this.#inner.anticipatedConcurrentIncomingUnidirectionalStreams = null;
      return;
    }
    const num = Number(value);
    if (!NumberIsFinite(num) || num < 0 || num > 65535) {
      throw new ERR_INVALID_ARG_VALUE(
        'anticipatedConcurrentIncomingUnidirectionalStreams',
        value,
        'must be an unsigned short (0..65535) or null',
      );
    }
    this.#inner.anticipatedConcurrentIncomingUnidirectionalStreams =
      MathTrunc(num);
  }

  /** @returns {number | null} */
  get anticipatedConcurrentIncomingBidirectionalStreams() {
    return this.#inner.anticipatedConcurrentIncomingBidirectionalStreams;
  }

  /** @param {number | null} value */
  set anticipatedConcurrentIncomingBidirectionalStreams(value) {
    if (value === null || value === undefined) {
      this.#inner.anticipatedConcurrentIncomingBidirectionalStreams = null;
      return;
    }
    const num = Number(value);
    if (!NumberIsFinite(num) || num < 0 || num > 65535) {
      throw new ERR_INVALID_ARG_VALUE(
        'anticipatedConcurrentIncomingBidirectionalStreams',
        value,
        'must be an unsigned short (0..65535) or null',
      );
    }
    this.#inner.anticipatedConcurrentIncomingBidirectionalStreams =
      MathTrunc(num);
  }

  get draining() {
    return this.#inner.draining.promise;
  }

  get ready() {
    return this.#inner.ready.promise;
  }

  get closed() {
    return this.#inner.closed.promise;
  }

  /** @type {WebTransportDatagramDuplexStream} */
  get datagrams() {
    if (typeof this.#inner.datagrams === 'undefined')
      throw new ERR_INVALID_STATE('Datagrams not defined');
    return this.#inner.datagrams;
  }
  /** @type {ReadableStream<WebTransportBidirectionalStream>} */
  get incomingBidirectionalStreams() {
    if (typeof this.#inner.incomingBidirectionalStreams === 'undefined')
      throw new ERR_INVALID_STATE('incomingBidirectionalStream is not defined');
    return this.#inner.incomingBidirectionalStreams;
  }

  /** @type {ReadableStream<WebTransportReceiveStream>} */
  get incomingUnidirectionalStreams() {
    if (typeof this.#inner.incomingUnidirectionalStreams === 'undefined')
      throw new ERR_INVALID_STATE('incomingUnidirectionalStream is not defined');
    return this.#inner.incomingUnidirectionalStreams;
  }

  get userData() {
    return this.#inner.userData;
  }

  get [kState]() {
    return this.#inner.state;
  }

  /**
   * @param {(() => void)} hook
   */
  [kSetCloseHook](hook) {
    this.#inner.closeHook = hook;
  }
}

module.exports = {
  WebTransportSessionImpl,
  konClose,
  konInitialError,
  kState,
  kSetCloseHook,
};
