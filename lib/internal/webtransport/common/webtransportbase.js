'use strict';

const {
  ArrayIsArray,
  SafeSet,
  Symbol,
  globalThis: primordialGlobalThis,
} = primordials;

const {
  codes: {
    ERR_INVALID_STATE,
    ERR_METHOD_NOT_IMPLEMENTED,
  },
} = require('internal/errors');
const { validateDictionary } = require('internal/validators');

const { DOMException, URL } = primordialGlobalThis;

// === SHARED WEBTRANSPORT COMMON CODE ===

/** @type {unique symbol} */
const kCreateClient = Symbol('kCreateClient');
/** @type {unique symbol} */
const kStartUpConnection = Symbol('kStartUpConnection');

/**
 * @typedef {import('@fails-components/webtransport-common').WebTransportCloseInfo} WebTransportCloseInfo
 * @typedef {import('@fails-components/webtransport-common').WebTransportBidirectionalStream}
 *   WebTransportBidirectionalStream
 * @typedef {import('@fails-components/webtransport-common').WebTransportReceiveStream} WebTransportReceiveStream
 * @typedef {import('@fails-components/webtransport-common').WebTransportSendStream} WebTransportSendStream
 * @typedef {import('@fails-components/webtransport-common').WebTransportSendStreamOptions}
 *   WebTransportSendStreamOptions
 * @typedef {import('@fails-components/webtransport-common').WebTransportCongestionControl}
 *   WebTransportCongestionControl
 * @typedef {import('@fails-components/webtransport-common').WebTransportSession} WebTransportSession
 * @typedef {import('@fails-components/webtransport-common/internal').WebTransportSessionImpl} HttpWTSession
 * @typedef {import('@fails-components/webtransport-common/internal').HttpClient} HttpClient
 */

/**
 * @typedef {object} WebTransportHash
 * @property {string} algorithm Hash algorithm name
 * @property {BufferSource} value Raw certificate hash value
 */

/**
 * @typedef {object} WebTransportOptions
 * @property {boolean} [allowPooling] Whether the connection can be pooled with other HTTP/3 connections
 * @property {boolean} [requireUnreliable] Whether the connection requires an unreliable transport (e.g., QUIC)
 * @property {WebTransportHash[]} [serverCertificateHashes] Hashes of server certificates to trust for the connection
 * @property {ReadableStreamType} [datagramsReadableType] Type of readable stream to use for incoming datagrams
 * @property {number} [quicConnectTimeout] Nonstandard option - timeout in ms for the QUIC handshake
 *   before rejecting or switching to HTTP/2
 * @property {number} [webTransportConnectTimeout] Nonstandard option - timeout in ms for the WebTransport handshake
 *   before rejecting or switching to HTTP/2
 * @property {WebTransportCongestionControl} [congestionControl] Application preference for congestion control
 * @property {number | null} [anticipatedConcurrentIncomingUnidirectionalStreams]
 *   Anticipated number of concurrent incoming unidirectional streams
 * @property {number | null} [anticipatedConcurrentIncomingBidirectionalStreams]
 *   Anticipated number of concurrent incoming bidirectional streams
 * @property {string[]} [protocols] Application-level subprotocols to negotiate during the handshake
 */

/**
 * @typedef {-1} QUICHE_LOG_OFF
 * @typedef {0} QUICHE_LOG_INFO
 * @typedef {1} QUICHE_LOG_WARNING
 * @typedef {2} QUICHE_LOG_ERROR
 * @typedef {3} QUICHE_LOG_FATAL
 * @typedef {QUICHE_LOG_OFF | QUICHE_LOG_INFO | QUICHE_LOG_WARNING | QUICHE_LOG_ERROR | QUICHE_LOG_FATAL} QUICHE_LOG
 */

/**
 * @typedef {WebTransportOptions & {
 *   host: string,
 *   port: string | number,
 *   quicheLogVerbose?: QUICHE_LOG,
 *   forceIpv6?: boolean,
 *   localPort?: number,
 *   nodenativequic?: boolean,
 *   sendBudget?: number
 * }} HttpWebTransportInit
 */

/**
 * @typedef {WebTransportSession} WebTransport
 */

/**
 * @implements {WebTransport}
 */
class WebTransportBase {
  /**
   * @param {string} url
   * @param {WebTransportOptions} [args]
   */
  constructor(url, args) {
    validateDictionary(args, 'options');
    if (!url) throw new DOMException('No URL supplied', 'SyntaxError');

    let ourl;
    try {
      ourl = new URL(url);
    } catch {
      throw new DOMException(`Invalid URL: ${url}`, 'SyntaxError');
    }

    if (ourl.protocol !== 'https:') {
      throw new DOMException(
        'URL scheme must be https for WebTransport',
        'SyntaxError',
      );
    }

    if (ourl.hash !== '') {
      throw new DOMException(
        'URL must not contain a fragment for WebTransport',
        'SyntaxError',
      );
    }

    const serverCertificateHashes = args?.serverCertificateHashes;
    if (
      args?.allowPooling &&
      serverCertificateHashes !== undefined &&
      ArrayIsArray(serverCertificateHashes) &&
      serverCertificateHashes.length > 0
    ) {
      throw new DOMException(
        'allowPooling cannot be used with serverCertificateHashes',
        'NotSupportedError',
      );
    }

    if (args?.protocols !== undefined && ArrayIsArray(args.protocols)) {
      const seen = new SafeSet();
      for (const proto of args.protocols) {
        if (
          typeof proto !== 'string' ||
          proto.length === 0 ||
          proto.length > 512 ||
          seen.has(proto)
        ) {
          throw new DOMException(
            'Invalid or duplicate protocol in WebTransportOptions.protocols',
            'SyntaxError',
          );
        }
        seen.add(proto);
      }
    }

    const host = ourl.hostname;
    let port = ourl.port;
    if (port === '') port = '443';
    const { sessionint, client } = this[kCreateClient]({ host, port, ...args });
    this.ready = sessionint.ready;
    this.closed = sessionint.closed;
    this.draining = sessionint.draining;

    this.datagrams = sessionint.datagrams;

    this.incomingBidirectionalStreams = sessionint.incomingBidirectionalStreams;

    this.incomingUnidirectionalStreams =
      sessionint.incomingUnidirectionalStreams;

    this.sessionint = sessionint;

    this[kStartUpConnection]({ client, sessionint, ourl });
  }

  /**
   * @param {HttpWebTransportInit} args
   * @returns {{sessionint: HttpWTSession, client: HttpClient}}
   * @abstract
   */
  [kCreateClient](args) {
    throw new ERR_METHOD_NOT_IMPLEMENTED('createClient');
  }

  /**
   * @param {{client: HttpClient, sessionint: HttpWTSession, ourl: URL}} args
   * @abstract
   */
  [kStartUpConnection]({ client, sessionint, ourl }) {
    throw new ERR_METHOD_NOT_IMPLEMENTED('startUpConnection');
  }

  get reliability() {
    const session = this.sessionint;

    if (!session) {
      // Should never happen as session is only removed when this instance is garbage collected
      throw new ERR_INVALID_STATE('Http3WTSession was undefined');
    }
    return session.reliability;
  }

  get congestionControl() {
    const session = this.sessionint;

    if (!session) {
      // Should never happen as session is only removed when this instance is garbage collected
      throw new ERR_INVALID_STATE('Http3WTSession was undefined');
    }
    return session.congestionControl;
  }

  getStats() {
    const session = this.sessionint;

    if (!session) {
      // Should never happen as session is only removed when this instance is garbage collected
      throw new ERR_INVALID_STATE('Http3WTSession was undefined');
    }
    return session.getStats();
  }

  /**
   * @param {BufferSource} label
   * @param {BufferSource} context
   * @param {number} outputLength
   * @returns {Promise<Uint8Array>}
   */
  exportKeyingMaterial(label, context, outputLength) {
    const session = this.sessionint;

    if (!session) {
      // Should never happen as session is only removed when this instance is garbage collected
      throw new ERR_INVALID_STATE('Http3WTSession was undefined');
    }
    return session.exportKeyingMaterial(label, context, outputLength);
  }

  /**
   * @param {WebTransportCloseInfo} [closeinfo]
   */
  close(closeinfo) {
    const session = this.sessionint;

    if (!session) {
      // Should never happen as session is only removed when this instance is garbage collected
      throw new ERR_INVALID_STATE('Http3WTSession was undefined');
    }

    return session.close(closeinfo);
  }

  /**
   * @param {WebTransportSendStreamOptions} [opts]
   * @returns {Promise<WebTransportBidirectionalStream>}
   */
  createBidirectionalStream(opts) {
    const session = this.sessionint;

    if (!session) {
      // Should never happen as session is only removed when this instance is garbage collected
      throw new ERR_INVALID_STATE('Http3WTSession was undefined');
    }

    return session.createBidirectionalStream(opts);
  }

  /**
   * @param {WebTransportSendStreamOptions} [opts]
   * @returns {Promise<WebTransportSendStream>}
   */
  createUnidirectionalStream(opts) {
    const session = this.sessionint;

    if (!session) {
      // Should never happen as session is only removed when this instance is garbage collected
      throw new ERR_INVALID_STATE('Http3WTSession was undefined');
    }

    return session.createUnidirectionalStream(opts);
  }

  createSendGroup() {
    const session = this.sessionint;

    if (!session) {
      // Should never happen as session is only removed when this instance is garbage collected
      throw new ERR_INVALID_STATE('Http3WTSession was undefined');
    }

    return session.createSendGroup();
  }

  get responseHeaders() {
    const session = this.sessionint;
    if (!session) return null;

    return session.responseHeaders;
  }

  get anticipatedConcurrentIncomingUnidirectionalStreams() {
    const session = this.sessionint;
    if (!session) return null;

    return session.anticipatedConcurrentIncomingUnidirectionalStreams;
  }

  /** @param {number | null} value */
  set anticipatedConcurrentIncomingUnidirectionalStreams(value) {
    const session = this.sessionint;
    if (!session) {
      throw new ERR_INVALID_STATE('Http3WTSession was undefined');
    }

    session.anticipatedConcurrentIncomingUnidirectionalStreams = value;
  }

  get anticipatedConcurrentIncomingBidirectionalStreams() {
    const session = this.sessionint;
    if (!session) return null;

    return session.anticipatedConcurrentIncomingBidirectionalStreams;
  }

  /** @param {number | null} value */
  set anticipatedConcurrentIncomingBidirectionalStreams(value) {
    const session = this.sessionint;
    if (!session) {
      throw new ERR_INVALID_STATE('Http3WTSession was undefined');
    }

    session.anticipatedConcurrentIncomingBidirectionalStreams = value;
  }

  get protocol() {
    const session = this.sessionint;
    if (!session) return '';

    return session.protocol;
  }
}

module.exports = {
  kCreateClient,
  kStartUpConnection,
  WebTransportBase,
};
