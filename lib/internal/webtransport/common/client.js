/// <reference types="node" />
'use strict';

const {
  FunctionPrototypeBind,
  Promise,
  PromisePrototypeThen,
  Symbol,
  globalThis: primordialGlobalThis,
} = primordials;

const { clearTimeout, setTimeout } = primordialGlobalThis;

const { lazyWebTransportException } = require('internal/webtransport/common/error');
const { konClose, kSetCloseHook } = require('internal/webtransport/common/session');
const { logger } = require('internal/webtransport/common/utils');

// === SHARED WEBTRANSPORT COMMON CODE ===

/** @type {unique symbol} */
const kSetSessionSetter = Symbol('kSetSessionSetter');

const pid = typeof process !== 'undefined' ? process.pid : 0;
const log = logger(`webtransport:httpclient(${pid})`);

/**
 * @typedef {import('./session.js').WebTransportSessionImpl} WebTransportSessionImpl
 * @typedef {import('./session.js').SetSessionObjCallback} SetSessionObjCallback
 * @typedef {import('./session.js').NativeWebTransportSessionControl} NativeWebTransportSessionControl
 * @typedef {import('./session.js').NativeWebTransportSessionStreamCreator} NativeWebTransportSessionStreamCreator
 * @typedef {import('./session.js').HttpWTSessionVisitorEventCurrent} HttpWTSessionVisitorEventCurrent
 * @typedef {{ algorithm?: string, value?: BufferSource }} WebTransportHash
 * @typedef {{
 *   allowPooling?: boolean,
 *   requireUnreliable?: boolean,
 *   serverCertificateHashes?: WebTransportHash[],
 *   congestionControl?: string,
 *   anticipatedConcurrentIncomingUnidirectionalStreams?: number | null,
 *   anticipatedConcurrentIncomingBidirectionalStreams?: number | null,
 *   protocols?: string[],
 *   [key: string]: any
 * }} HttpWebTransportInit
 */

/**
 * @typedef {object} NativeClientOptions
 * @property {number | string} port Remote server port to connect to.
 * @property {string} host Remote server hostname or IP address.
 * @property {WebTransportHash[]} [serverCertificateHashes] List of allowed server certificate hashes.
 * @property {number} [localPort] Local UDP port to bind the client socket to.
 * @property {boolean} [allowPooling] Whether to allow pooling the WebTransport session over an existing connection.
 * @property {boolean} [forceIpv6] Whether to force using IPv6 for the connection.
 * @property {number} [initialBidirectionalSendStreams] Initial limit of bidirectional streams the client can open.
 * @property {number} [initialBidirectionalReceiveStreams] Initial limit of bidirectional streams the peer can open.
 * @property {number} [initialUnidirectionalSendStreams] Initial limit of unidirectional streams the client can open.
 * @property {number} [initialUnidirectionalReceiveStreams] Initial limit of unidirectional streams the peer can open.
 * @property {number} [initialStreamFlowControlWindow] Initial flow control receive window size for streams in bytes.
 * @property {boolean} [streamShouldAutoTuneReceiveWindow] Whether stream flow control receive windows should auto-tune.
 * @property {number} [streamFlowControlWindowSizeLimit] Max size limit for auto-tuned stream receive window.
 * @property {number} [initialSessionFlowControlWindow] Initial session flow control receive window in bytes.
 * @property {boolean} [sessionShouldAutoTuneReceiveWindow] Whether session receive windows auto-tune.
 * @property {number} [sessionFlowControlWindowSizeLimit] Max size limit for auto-tuned session receive window.
 * @property {string[]} [protocols] Application-level subprotocols to negotiate during the handshake.
 */

/**
 * @typedef {object} ClientConnectedEvent
 * @property {boolean} success Whether the underlying client connection succeeded.
 */

/**
 * @typedef {object} ClientWebtransportSupportEvent
 * @property {string} [selectedProtocol] The subprotocol selected by the server, if any.
 */

/**
 * @typedef {HttpWTSessionVisitorEventCurrent & {responseHeader: object}} HttpWTClientSessionVisitorEventCurrent
 * @typedef {HttpWTClientSessionVisitorEventCurrent} HttpWTClientSessionVisitorEvent
 */

/**
 * @typedef {object} HttpClientEventHandler
 * @property {(evt: ClientConnectedEvent) => void} onClientConnected
 *   Called when the client connection attempt completes.
 * @property {(evt: ClientWebtransportSupportEvent) => void} onClientWebTransportSupport
 *   Called when server WebTransport support is confirmed.
 * @property {(evt: HttpWTClientSessionVisitorEvent | undefined) => void} onHttpWTSessionVisitor
 *   Called when a WebTransport session visitor is ready.
 */

/**
 * @typedef {HttpWebTransportInit & {
 *   forceReliable?: any,
 *   forceIpv6?: boolean,
 *   localPort?: number,
 *   initialStreamFlowControlWindow?: number,
 *   streamShouldAutoTuneReceiveWindow?: boolean,
 *   streamFlowControlWindowSizeLimit?: number,
 *   initialSessionFlowControlWindow?: number,
 *   sessionShouldAutoTuneReceiveWindow?: boolean,
 *   sessionFlowControlWindowSizeLimit?: number,
 *   createReliableClient?: (client: HttpClient) => any,
 *   createUnreliableClient?: (client: HttpClient) => any
 * }} HttpClientInit
 */

/**
 * @implements {HttpClientEventHandler}
 */
class HttpClient {
  /**
   * @param {HttpClientInit} args
   */
  constructor(args) {
    /** @type {HttpClientInit| undefined} */
    this.args = args;

    /** @type {{ resolve: (value?: any) => void, reject: (err?: Error) => void} | null | undefined} */
    this.sessionProm = null;

    /** @type {Promise<void> | undefined} */
    this.sessionobj = PromisePrototypeThen(
      new Promise(
        (
          /** @type {(value?: any) => void} */ resolve,
          /** @type {(err?: Error) => void} */ reject,
        ) => {
          this.sessionProm = { resolve, reject };
        },
      ),
      undefined,
      () => {},
    ); // Add default handler if no one cares
    /** @type {WebTransportSessionImpl | null | undefined} */
    this.sessionobjint = null;
    /** @type {SetSessionObjCallback | null | undefined} */
    this.setSessionObj = null;
    this.closeHookSession = FunctionPrototypeBind(this.closeHookSession, this);

    /** @type {{ resolve: (value?: any) => void, reject: (err?: Error) => void} | null | undefined} */
    this.webtransportProm = null;
    /** @type {{ resolve: (value?: any) => void, reject: (err?: Error) => void} | null | undefined} */
    this.quicconnectedProm = null;

    this._quicConnectTimeout = args.quicConnectTimeout ?? 3000;
    this._webTransportConnectTimeout = args.webTransportConnectTimeout ?? 1000;
  }

  /**
   * @param {object} args
   * @param {boolean} args.createTransport
   * @param {string} args.path
   */
  async handleConnection({ createTransport, path }) {
    if (createTransport) await this.createTransportInt({ path });

    this.quicconnected = new Promise(
      (
        /** @type {(value?: any) => void} */ resolve,
        /** @type {(err?: Error) => void} */ reject,
      ) => {
        this.quicconnectedProm = { resolve, reject };
      },
    );
    this.webtransport = new Promise(
      (
        /** @type {(value?: any) => void} */ resolve,
        /** @type {(err?: Error) => void} */ reject,
      ) => {
        this.webtransportProm = { resolve, reject };
      },
    );

    const timeout = setTimeout(() => {
      if (this.quicconnectedProm) {
        log.error('quic connection timeout for path:', path);
        this.quicconnectedProm.reject(
          lazyWebTransportException('Opening handshake failed.', {
            source: 'session',
          }),
        );
        delete this.quicconnectedProm;
      }
    }, this._quicConnectTimeout);
    try {
      await this.quicconnected;
    } finally {
      clearTimeout(timeout);
    }
  }

  /**
   * @param {WebTransportSessionImpl} sessionobj
   * @param {string} path
   * @returns {Promise<void>}
   */
  async createWTSession(sessionobj, path) {
    // Now create Webtransport session
    const timeout = setTimeout(() => {
      if (this.webtransportProm) {
        log.error('webtransport connection timeout');
        this.webtransportProm.reject(
          lazyWebTransportException('Opening handshake failed.', {
            source: 'session',
          }),
        );
        delete this.webtransportProm;
      }
    }, this._webTransportConnectTimeout);
    try {
      await this.webtransport; // Wait for webtransport support
    } finally {
      clearTimeout(timeout);
    }

    // Ok now we open the session
    this.sessionobjint = sessionobj;
    this.transportInt.openWTSession(path);

    // We wait for a new session
    const sessobj = await this.sessionobj;

    delete this.sessionobj;

    return sessobj;
  }

  closeHookSession() {
    if (this.stopped) return;
    this.stopped = true;
    if (this.transportInt != null) {
      this.transportInt.closeClient();
    }
  }

  /**
   * @param {import('./session.js').SessionCloseEvent} args
   */
  onClientError(args) {
    if (this.quicconnectedProm) {
      this.quicconnectedProm.reject(
        lazyWebTransportException('Opening handshake failed.', {
          source: 'session',
        }),
      );
      delete this.quicconnectedProm;
    } else if (this.webtransportProm) {
      this.webtransportProm.reject(
        lazyWebTransportException('Opening handshake failed.', {
          source: 'session',
        }),
      );
      delete this.webtransportProm;
    }
    if (this.sessionobjint != null) {
      this.sessionobjint[konClose](args);
    }
  }

  /**
   * @param {ClientConnectedEvent} args
   */
  onClientConnected(args) {
    this.transportIntSwitchToReliable = undefined;
    if (this.quicconnectedProm) {
      if (args.success) this.quicconnectedProm.resolve();
      else
        this.quicconnectedProm.reject(
          lazyWebTransportException('Opening handshake failed.', {
            source: 'session',
          }),
        );
      delete this.quicconnectedProm;
    } else if (args.success)
      throw lazyWebTransportException('Client connected with no pending promise', {
        source: 'session',
      });
  }

  /**
   * @param {ClientWebtransportSupportEvent} args
   */

  onClientWebTransportSupport(args) {
    if (this.webtransportProm) {
      this.webtransportProm.resolve();
      delete this.webtransportProm;
    }
  }

  /**
   * @param {SetSessionObjCallback} setter
   */
  [kSetSessionSetter](setter) {
    this.setSessionObj = setter;
  }

  /**
   * @param {HttpWTClientSessionVisitorEvent|undefined} args
   */
  onHttpWTSessionVisitor(args) {
    if (typeof args === 'undefined') {
      if (this.sessionobjint)
        this.sessionobjint[konClose]({
          errorcode: 0,
          error: 'Session stream errored',
        });
      this.closeHookSession();
      return;
    }
    /** @type {NativeWebTransportSessionControl|undefined} */
    let control;
    /** @type {NativeWebTransportSessionStreamCreator|undefined} */
    let creator;
    if (
      args &&
      'control' in args &&
      'creator' in args &&
      args.control &&
      args.creator
    ) {
      control = args.control;
      creator = args.creator;
    } else {
      return;
    }

    if (this.sessionProm && this.sessionobjint) {
      this.setSessionObj?.({
        control: control,
        creator: creator,
        reliable: !!args.reliable,
        responseHeader: args.responseHeader,
        isclient: true,
        sendBudget: args.sendBudget,
      });
      delete this.setSessionObj;
      this.sessionobjint[kSetCloseHook](this.closeHookSession);
      delete this.sessionobjint;
      this.sessionProm.resolve(this.sessionobjint);
      delete this.sessionProm;
    }
    return this.sessionobjint;
  }

  /**
   * @param {{path: string}} [args]
   */
  async createTransportInt(args) {
    const path = args?.path;
    if (this.transportInt != null) {
      return;
    }

    try {
      // @ts-ignore
      if (this.args?.forceReliable || !this.args.createUnreliableClient) {
        // Internal option for unit tests only
        // @ts-ignore
        this.transportInt = this.args.createReliableClient(this);
      } else {
        if (!this.args?.requireUnreliable) {
          const savedArgs = this.args;
          this.transportIntSwitchToReliable = () => {
            if (this.transportInt != null) {
              this.transportInt.closeClient();
            }
            // @ts-ignore
            this.transportInt = savedArgs.createReliableClient(this);
            this.transportInt.jsobj = this;
            if (this.transportInt.createTransport) {
              this.transportInt.createTransport({ path });
            }
            this.transportIntSwitchToReliable = undefined;
          };
        }
        // @ts-ignore
        this.transportInt = await this.args.createUnreliableClient(this);
      }
    } catch (/** @type {any} */ err) {
      const error = lazyWebTransportException('Opening handshake failed.');
      error.stack = err.stack;

      throw error;
    }
    delete this.args;
    this.transportInt.jsobj = this;
    if (this.transportInt.createTransport) {
      this.transportInt.createTransport({ path });
    }
  }
}

module.exports = {
  HttpClient,
  kSetSessionSetter,
};
