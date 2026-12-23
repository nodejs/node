'use strict';

const {
  BigInt,
  NumberIsInteger,
  SymbolAsyncIterator,
  globalThis,
} = primordials;

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
    ERR_OUT_OF_RANGE,
  },
} = require('internal/errors');

const {
  validateBoolean,
  validateFunction,
  validateObject,
} = require('internal/validators');
const {
  isUint8Array,
} = require('internal/util/types');

const { supportedVersions } = require('internal/capsules/parser/websocketcommon');
const {
  parseWebTransportInit,
  createWebTransportInit,
} = require('internal/capsules/webtransportinit');
// Temporary import/export
const {
  readVarInt,
  writeVarInt,
  lengthVarInt,
} = require('internal/capsules/parser/bufferHelper');
const { CapsuleWebTransportSession } = require('internal/capsules/session');
const { createStream } = require('internal/capsules/stream');
const { WebTransportCapsules } = require('internal/capsules/parser/webtransportcapsules');

// === SHARED CAPSULE CODE ===

const SETTINGS_WT_ENABLED = 0x2b67;
const SETTINGS_WT_INITIAL_MAX_DATA = 0x2b61;
const SETTINGS_WT_INITIAL_MAX_STREAM_DATA_UNI = 0x2b62;
const SETTINGS_WT_INITIAL_MAX_STREAM_DATA_BIDI_LOCAL = 0x2b63;
const SETTINGS_WT_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE = 0x2b66;
const SETTINGS_WT_INITIAL_MAX_STREAMS_UNI = 0x2b64;
const SETTINGS_WT_INITIAL_MAX_STREAMS_BIDI = 0x2b65;
const SETTINGS_WT_SET = [
  SETTINGS_WT_ENABLED,
  SETTINGS_WT_INITIAL_MAX_DATA,
  SETTINGS_WT_INITIAL_MAX_STREAM_DATA_UNI,
  SETTINGS_WT_INITIAL_MAX_STREAM_DATA_BIDI_LOCAL,
  SETTINGS_WT_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE,
  SETTINGS_WT_INITIAL_MAX_STREAMS_UNI,
  SETTINGS_WT_INITIAL_MAX_STREAMS_BIDI,
];


/**
 * @type {typeof import("./parser/node/capsuleparser.js").Http2CapsuleParser}}
 */
let Http2CapsuleParser;
/**
 * @type {typeof import("./parser/node/websocketparser.js").WebSocketParser }
 */
let WebSocketParser;

/**
 * @param {object} options
 * @param {typeof import("./parser/node/capsuleparser.js").Http2CapsuleParser} options.Http2CapsuleParser
 * @param {typeof import("./parser/node/websocketparser.js").WebSocketParser} options.WebSocketParser
 */

function setupNodejsParser({
  Http2CapsuleParser: Http2CapsuleParserImport,
  WebSocketParser: WebSocketParserImport,
}) {
  Http2CapsuleParser = Http2CapsuleParserImport;
  WebSocketParser = WebSocketParserImport;
}

/**
 * @type {typeof import("./parser/browser/browserparser.js").BrowserParser}}
 */
let BrowserParser;

/**
 * @param {object} options
 * @param {typeof import("./parser/browser/browserparser.js").BrowserParser} options.BrowserParser
 */

function setupBrowserParser({ BrowserParser: BrowserParserImport }) {
  BrowserParser = BrowserParserImport;
}

/**
 *
 * @param {bigint|number|undefined} value
 * @param {string} name
 */
function validateNumberOrBigIntOrUndefined(value, name) {
  if (
    typeof value !== 'bigint' &&
    typeof value !== 'number' &&
    typeof value !== 'undefined'
  ) {
    throw new ERR_INVALID_ARG_TYPE(name, ['bigint', 'number'], value);
  }
  if (typeof value === 'number' && !NumberIsInteger(value)) {
    throw new ERR_OUT_OF_RANGE(name, 'an integer', value);
  }
}

/**
 * @typedef {import('./session.js').CapsParserControlable} CapsParserControlable
 * @typedef {import('./parser/parserbasehttp2.js').QuicStreamLike} QuicStreamLike
 */

/**
 * Create a CapsuleWebtransport session from a WebSocket ws (i.e. compatible to the
 * Browser client), a Http2Stream, Socket, or QuicStream (stream).
 * @param {object} options
 * @param {WebSocket} [options.ws] WebSocket object compatible to the Browser
 *   WebSocket interface
 * @param {import('node:http2').Http2Stream|import('node:net').Socket|QuicStreamLike} [options.stream]
 *   Http2Stream, Socket, or QuicStream for the capsule stream.
 * @param {boolean} options.isclient indicates, if we are a client stream
 * @param {boolean} [options.iswebsocket] if true [default false], instead of the
 *   capsule syntax [draft-ietf-webtrans-http2-16], a syntax compatible to Websocket
 *   framing is used [draft-richter-webtransport-websocket-04], so that WebTransport
 *   can be polyfilled.
 * @param {bigint|number} [options.streamFlowControlWindow] size of the stream flow control
 *   window signaled to the remote [default 16kB]
 * @param {bigint|number} [options.maxStreamFlowControlWindow] maximum size of the
 *   stream flow control window signaled to the remote [default 6MB]
 * @param {boolean} [options.shouldAutoTuneStreamReceiveWindow] indicates if the
 *   flowcontroller of the stream should autotune the window [default true]
 * @param {bigint|number} [options.maxBidirectionalIncomingStreams] maximum number
 *   of allowed incoming bidirectional streams signalled by flowcontrol [default 100]
 * @param {bigint|number} [options.maxUnidirectionalIncomingStreams] maximum number
 *   of allowed incoming unidirectional streams signalled by flowcontrol [default 100]
 * @param {bigint|number} [options.sessionFlowControlWindow] size of the session flow control
 *   window signaled to the remote [default 16kB]
 * @param {boolean} [options.shouldAutoTuneSessionReceiveWindow] indicates if the
 *   flowcontroller of the session should autotune the window [default true]
 * @param {bigint|number} [options.maxSessionFlowControlWindow] maximum size of the
 *   session flow control window signaled to the remote [default 15MB]
 * @param {(controller: CapsParserControlable) => void } [options.installCloseHandlers] callback
 *   where closehandler can be installed that close the capsule stream externally
 * @param {ReturnType<typeof import('node:http2').getDefaultSettings>} [options.remoteSettings]
 *   remote settings object used to set initial flow control values. If the protocol allows it, it
 *   should always be provided
 * @param {import('node:http2').IncomingHttpHeaders} [options.headers]
 *   HTTP/2 headers object (mandatory for HTTP/2 on both client and server).
 * @param {Uint8Array} [options.head] some initial bytes, that arrived before flow control.
 * @returns  {CapsuleWebTransportSession}
 */
function createCapsuleWebtransportSession(options) {
  validateObject(options, 'options');
  const {
    ws,
    stream,
    isclient,
    iswebsocket,
    streamFlowControlWindow,
    maxStreamFlowControlWindow,
    shouldAutoTuneStreamReceiveWindow,
    maxBidirectionalIncomingStreams,
    maxUnidirectionalIncomingStreams,
    sessionFlowControlWindow,
    shouldAutoTuneSessionReceiveWindow,
    maxSessionFlowControlWindow,
    installCloseHandlers,
    remoteSettings,
    headers,
    head,
  } = options;

  if (typeof ws === 'undefined' && typeof stream === 'undefined')
    throw new ERR_INVALID_ARG_VALUE(
      'options.ws|options.stream you must provide at least one of the arguments',
    );

  if (typeof ws !== 'undefined' && typeof stream !== 'undefined')
    throw new ERR_INVALID_ARG_VALUE(
      'options.ws|options.stream you must provide only one of the arguments',
      ws,
      stream,
    );
  if (typeof ws !== 'undefined') {
    if (
      !(ws instanceof globalThis.WebSocket) ||
      typeof ws.readyState !== 'number'
    ) {
      throw new ERR_INVALID_ARG_VALUE(
        'options.ws is not an instance of WebSocket',
        ws,
      );
    }
  }
  if (typeof stream !== 'undefined') {
    const isDuplex =
      typeof stream === 'object' &&
      stream !== null &&
      // @ts-ignore
      typeof stream.write === 'function' &&
      // @ts-ignore
      typeof stream.end === 'function';
    const isQuic =
      typeof stream === 'object' &&
      stream !== null &&
      // @ts-ignore
      typeof stream[SymbolAsyncIterator] === 'function' &&
      // @ts-ignore
      typeof stream.resetStream === 'function';
    if (!isDuplex && !isQuic) {
      throw new ERR_INVALID_ARG_VALUE('options.stream', stream);
    }
  }

  /* validators */
  validateBoolean(isclient, 'options.isclient');
  if (typeof iswebsocket !== 'undefined')
    validateBoolean(iswebsocket, 'options.iswebsocket');
  validateNumberOrBigIntOrUndefined(
    streamFlowControlWindow,
    'options.streamFlowControlWindow',
  );
  validateNumberOrBigIntOrUndefined(
    maxStreamFlowControlWindow,
    'options.maxStreamFlowControlWindow',
  );
  if (typeof shouldAutoTuneStreamReceiveWindow !== 'undefined')
    validateBoolean(
      shouldAutoTuneStreamReceiveWindow,
      'options.shouldAutoTuneStreamReceiveWindow',
    );
  validateNumberOrBigIntOrUndefined(
    maxBidirectionalIncomingStreams,
    'options.maxBidirectionalIncomingStreams',
  );
  validateNumberOrBigIntOrUndefined(
    maxUnidirectionalIncomingStreams,
    'options.maxUnidirectionalIncomingStreams',
  );
  validateNumberOrBigIntOrUndefined(
    sessionFlowControlWindow,
    'options.sessionFlowControlWindow',
  );
  validateNumberOrBigIntOrUndefined(
    maxSessionFlowControlWindow,
    'options.maxSessionFlowControlWindow',
  );
  if (typeof shouldAutoTuneSessionReceiveWindow !== 'undefined')
    validateBoolean(
      shouldAutoTuneSessionReceiveWindow,
      'options.shouldAutoTuneSessionReceiveWindow',
    );

  if (typeof remoteSettings !== 'undefined') {
    validateObject(remoteSettings, 'options.remoteSettings');
    // @ts-ignore
    if (typeof remoteSettings.customSettings !== 'undefined') {
      validateObject(
        // @ts-ignore
        remoteSettings.customSettings,
        'options.remoteSettings.customSettings',
      );
    }
  }
  if (typeof installCloseHandlers !== 'undefined')
    validateFunction(installCloseHandlers, 'installCloseHandler');

  if (typeof head !== 'undefined' && !isUint8Array(head)) {
    throw new ERR_INVALID_ARG_TYPE('head', ['Uint8Array'], head);
  }
  if (
    (!iswebsocket && typeof stream !== 'undefined') ||
    typeof headers !== 'undefined'
  ) {
    validateObject(headers, 'options.headers');
  }

  /** @type {import('./webtransportinit.js').WebTransportInitParams} */
  let wtInit = /** @type {any} */ ({ __proto__: null });
  if (typeof headers !== 'undefined') {
    const parsed = parseWebTransportInit(headers['webtransport-init']);
    if (parsed.error || !parsed.value) {
      throw new ERR_INVALID_ARG_VALUE(
        'options.headers.webtransport-init',
        headers['webtransport-init'],
        parsed.error,
      );
    }
    wtInit = parsed.value;
  }

  /** @type {bigint} */
  let initialStreamSendWindowOffsetBidi;
  /** @type {bigint} */
  let initialStreamSendWindowOffsetUnidi;
  /** @type {bigint} */
  let initialStreamReceiveWindowOffset;
  /** @type {boolean} */
  let streamShouldAutoTuneReceiveWindow;
  /** @type {bigint} */
  let streamReceiveWindowSizeLimit;

  /** @type {bigint} */
  let sendWindowOffset;
  /** @type {bigint} */
  let receiveWindowOffset;
  /** @type {boolean} */
  let shouldAutoTuneReceiveWindow;
  /** @type {bigint} */
  let receiveWindowSizeLimit;
  /** @type {bigint} */
  let initialBidirectionalSendStreams; // TODO, once supported by node, use initial settings
  /** @type {bigint} */
  const initialBidirectionalReceiveStreams = BigInt(
    maxBidirectionalIncomingStreams ?? 100,
  );
  /** @type {bigint} */
  let initialUnidirectionalSendStreams; // TODO, once supported by node, use initial settings
  /** @type {bigint} */
  const initialUnidirectionalReceiveStreams = BigInt(
    maxUnidirectionalIncomingStreams ?? 100,
  );

  if (typeof ws !== 'undefined') {
    initialStreamSendWindowOffsetBidi = 0n;
    initialStreamSendWindowOffsetUnidi = 0n;
    initialStreamReceiveWindowOffset = BigInt(
      streamFlowControlWindow ?? 16 * 1024,
    ); // 16 KB
    streamShouldAutoTuneReceiveWindow =
      shouldAutoTuneStreamReceiveWindow ?? true;
    streamReceiveWindowSizeLimit = BigInt(
      maxStreamFlowControlWindow ?? 6 * 1024 * 1024,
    );
    sendWindowOffset = 0n;
    receiveWindowOffset = BigInt(sessionFlowControlWindow ?? 16 * 1024); // 16 KB
    shouldAutoTuneReceiveWindow = shouldAutoTuneSessionReceiveWindow ?? true;
    receiveWindowSizeLimit = BigInt(
      maxSessionFlowControlWindow ?? 15 * 1024 * 1024,
    );
    initialBidirectionalSendStreams = 0n;
    initialUnidirectionalSendStreams = 0n;
  } else if (typeof stream !== 'undefined') {
    const {
      [SETTINGS_WT_INITIAL_MAX_STREAMS_BIDI]:
        remoteBidirectionalStreams = undefined,
      [SETTINGS_WT_INITIAL_MAX_STREAMS_UNI]:
        remoteUnidirectionalStreams = undefined,
      [SETTINGS_WT_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE]:
        remoteBidirectionalStreamFlowControlWindow = undefined,
      [SETTINGS_WT_INITIAL_MAX_STREAM_DATA_BIDI_LOCAL]:
        localBidirectionalStreamFlowControlWindow = undefined,
      [SETTINGS_WT_INITIAL_MAX_STREAM_DATA_UNI]:
        remoteUnidirectionalStreamFlowControlWindow = undefined,
      [SETTINGS_WT_INITIAL_MAX_DATA]: remoteSessionFlowControlWindow = undefined,
      // @ts-ignore
    } = remoteSettings?.customSettings ?? {};
    // http2 case
    initialStreamSendWindowOffsetBidi = BigInt(
      remoteBidirectionalStreamFlowControlWindow ?? 0,
    );
    initialStreamSendWindowOffsetUnidi = BigInt(
      remoteUnidirectionalStreamFlowControlWindow ?? 0,
    );
    initialStreamReceiveWindowOffset = BigInt(
      localBidirectionalStreamFlowControlWindow ?? streamFlowControlWindow ?? 0,
    );
    streamShouldAutoTuneReceiveWindow =
      shouldAutoTuneStreamReceiveWindow ?? true;
    streamReceiveWindowSizeLimit = BigInt(
      maxStreamFlowControlWindow ?? 6 * 1024 * 1024,
    );
    sendWindowOffset = BigInt(remoteSessionFlowControlWindow ?? 0);
    receiveWindowOffset = BigInt(sessionFlowControlWindow ?? 16 * 1024); // 16 KB
    shouldAutoTuneReceiveWindow = shouldAutoTuneSessionReceiveWindow ?? true;
    receiveWindowSizeLimit = BigInt(
      maxSessionFlowControlWindow ?? 15 * 1024 * 1024,
    );
    initialBidirectionalSendStreams = BigInt(remoteBidirectionalStreams ?? 0);
    initialUnidirectionalSendStreams = BigInt(remoteUnidirectionalStreams ?? 0);
    // draft-ietf-webtrans-http2-16 Section 4.3.2:
    // WebTransport-Init values MUST be >= the corresponding SETTINGS values.
    if (typeof wtInit.br !== 'undefined') {
      if (
        typeof remoteBidirectionalStreams !== 'undefined' &&
        wtInit.br < initialBidirectionalSendStreams
      ) {
        throw new ERR_INVALID_ARG_VALUE(
          'options.headers.webtransport-init.br',
          wtInit.br,
          'must be greater than or equal to SETTINGS_WT_INITIAL_MAX_STREAMS_BIDI',
        );
      }
      initialBidirectionalSendStreams = wtInit.br;
    }
    if (typeof wtInit.u !== 'undefined') {
      if (
        typeof remoteUnidirectionalStreams !== 'undefined' &&
        wtInit.u < initialUnidirectionalSendStreams
      ) {
        throw new ERR_INVALID_ARG_VALUE(
          'options.headers.webtransport-init.u',
          wtInit.u,
          'must be greater than or equal to SETTINGS_WT_INITIAL_MAX_STREAMS_UNI',
        );
      }
      initialUnidirectionalSendStreams = wtInit.u;
    }
  } else {
    throw new ERR_INVALID_ARG_VALUE(
      'options.ws|options.stream',
      options,
      'must supply a stream or ws object',
    );
  }
  const capsuleSession = new CapsuleWebTransportSession({
    isclient,
    createParser: (
      /** @type {CapsuleWebTransportSession} */ nativesession,
      /** @type  {CapsParserControlable} */ sessionControlable,
    ) => {
      let session;
      if (typeof ws !== 'undefined') {
        session = new BrowserParser({
          ws,
        });
      } else if (typeof stream !== 'undefined') {
        if (isclient || (!isclient && !iswebsocket)) {
          session = new Http2CapsuleParser({
            stream,
          });
        } else {
          // websocket case
          session = new WebSocketParser({
            stream,
          });
        }
        if (head && head.byteLength > 0) session.parseData([head]);
      } else {
        throw new ERR_INVALID_ARG_VALUE(
          'options.ws|options.stream',
          options,
          'must supply a stream or ws object',
        );
      }
      const capsules = new WebTransportCapsules({
        capsuleParser: session,
        nativesession,
        sessionControlable,
        isclient,
        initialStreamSendWindowOffsetBidi,
        initialStreamSendWindowOffsetUnidi,
        initialStreamReceiveWindowOffset,
        streamShouldAutoTuneReceiveWindow,
        streamReceiveWindowSizeLimit,
        createStream,
      });
      session.setCapsuleSink(capsules.capsuleSink);
      if (installCloseHandlers) {
        installCloseHandlers(sessionControlable);
      }
      return session;
    },
    sendWindowOffset,
    receiveWindowOffset,
    shouldAutoTuneReceiveWindow,
    receiveWindowSizeLimit,
    initialBidirectionalSendStreams, // TODO, once supported by node, use initial settings
    initialBidirectionalReceiveStreams,
    initialUnidirectionalSendStreams, // TODO, once supported by node, use initial settings
    initialUnidirectionalReceiveStreams,
  });

  return capsuleSession;
}

// temporary export

module.exports = {
  supportedVersions,
  readVarInt,
  writeVarInt,
  lengthVarInt,
  SETTINGS_WT_ENABLED,
  SETTINGS_WT_INITIAL_MAX_DATA,
  SETTINGS_WT_INITIAL_MAX_STREAM_DATA_UNI,
  SETTINGS_WT_INITIAL_MAX_STREAM_DATA_BIDI_LOCAL,
  SETTINGS_WT_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE,
  SETTINGS_WT_INITIAL_MAX_STREAMS_UNI,
  SETTINGS_WT_INITIAL_MAX_STREAMS_BIDI,
  SETTINGS_WT_SET,
  setupNodejsParser,
  setupBrowserParser,
  createCapsuleWebtransportSession,
  createWebTransportInit,
};
