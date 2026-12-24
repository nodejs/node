'use strict';

const {
  ArrayBufferIsView,
  ArrayPrototypeJoin,
  ArrayPrototypeMap,
  ArrayPrototypeSome,
  DataView,
  DataViewPrototypeGetBuffer,
  DataViewPrototypeGetByteLength,
  DataViewPrototypeGetByteOffset,
  Date,
  DatePrototypeGetTime,
  Number,
  NumberParseInt,
  RegExpPrototypeSymbolReplace,
  StringPrototypeSplit,
  TypedArrayPrototypeGetBuffer,
  TypedArrayPrototypeGetByteLength,
  TypedArrayPrototypeGetByteOffset,
  Uint8Array,
} = primordials;

const { Buffer } = require('buffer');
const { connect, constants: http2constants } = require('internal/http2/core');
const { clearInterval, setInterval } = require('timers');
const { logger } = require('internal/webtransport/common/utils');
const { lazyWebTransportException } = require('internal/webtransport/common/error');
const {
  createCapsuleWebtransportSession,
  SETTINGS_WT_INITIAL_MAX_DATA,
  SETTINGS_WT_ENABLED,
  SETTINGS_WT_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE,
  SETTINGS_WT_INITIAL_MAX_STREAM_DATA_UNI,
  SETTINGS_WT_INITIAL_MAX_STREAMS_BIDI,
  SETTINGS_WT_INITIAL_MAX_STREAMS_UNI,
  SETTINGS_WT_SET,
  createWebTransportInit,
} = require('internal/capsules/index');

// === SHARED WEBTRANSPORT CLIENT CODE ===

const log = logger(`webtransport:http2:node:client(${process?.pid})`);

/**
 * @typedef {import('@fails-components/webtransport-capsules').CapsParserControlable} CapsParserControlable
 */

class Http2WebTransportClient {
  /**
   * @param {import('@fails-components/webtransport-common/internal').NativeClientOptions} args
   */
  constructor(args) {
    let port = args?.port;
    if (typeof port === 'undefined') port = 443;
    this.port = Number(port);
    this.hostname = args?.host || 'localhost';
    /**
     * @type {import('@fails-components/webtransport-common/internal')
     *   .NativeClientOptions['serverCertificateHashes']}
     */
    this.serverCertificateHashes = args?.serverCertificateHashes || undefined;
    this.protocols = args?.protocols || [];
    this.localPort = Number(args?.localPort) || undefined;
    this.allowPooling = args?.allowPooling || false;
    this.forceIpv6 = args?.forceIpv6 || false;
    this.initialStreamFlowControlWindow =
      args?.initialStreamFlowControlWindow || 16 * 1024; // 16 KB
    this.initialSessionFlowControlWindow =
      args?.initialSessionFlowControlWindow || 16 * 1024; // 16 KB

    this.initialBidirectionalStreams =
      args?.initialBidirectionalSendStreams || 100;
    this.initialUnidirectionalStreams =
      args?.initialUnidirectionalSendStreams || 100;

    this.streamShouldAutoTuneReceiveWindow =
      args.streamShouldAutoTuneReceiveWindow || true;
    this.streamFlowControlWindowSizeLimit =
      args?.streamFlowControlWindowSizeLimit || 6 * 1024 * 1024;

    this.sessionShouldAutoTuneReceiveWindow =
      args.sessionShouldAutoTuneReceiveWindow || true;
    this.sessionFlowControlWindowSizeLimit =
      args?.sessionFlowControlWindowSizeLimit || 15 * 1024 * 1024;
    /** @type {import('@fails-components/webtransport-common/internal').HttpClient} */
    // @ts-ignore
    this.jsobj = undefined; // The transport will set this
    this.connected = false;
  }

  createTransport() {
    /**
     * @param {string} hostname
     * @param {import('node:tls').PeerCertificate} cert
     * @returns {boolean}
     */
    const webTransportVerifier = (hostname, cert) => {
      if (
        this.serverCertificateHashes &&
        ArrayPrototypeSome(
          this.serverCertificateHashes,
          (
            /** @type {import('@fails-components/webtransport-common').WebTransportHash} */ el,
          ) => {
            if (el.algorithm !== 'sha-256') return false;
            const cbytes = ArrayPrototypeMap(
              StringPrototypeSplit(cert.fingerprint256, ':'),
              (/** @type {string} */ part) => NumberParseInt(part, 16),
            );
            let val;
            if (Buffer.isBuffer(el.value)) {
              val = el.value;
            } else if (ArrayBufferIsView(el.value)) {
              if (el.value instanceof DataView) {
                val = new Uint8Array(
                  DataViewPrototypeGetBuffer(el.value),
                  DataViewPrototypeGetByteOffset(el.value),
                  DataViewPrototypeGetByteLength(el.value),
                );
              } else {
                val = new Uint8Array(
                  TypedArrayPrototypeGetBuffer(el.value),
                  TypedArrayPrototypeGetByteOffset(el.value),
                  TypedArrayPrototypeGetByteLength(el.value),
                );
              }
            } else {
              val = new Uint8Array(el.value);
            }
            const valLen = TypedArrayPrototypeGetByteLength(val);
            if (cbytes.length !== valLen) return false;
            for (let i = 0; i < valLen; i++) {
              if (val[i] !== cbytes[i]) return false;
            }
            const curdate = new Date();

            if (
              new Date(cert.valid_from) > curdate ||
              new Date(cert.valid_to) < curdate
            )
              return false;

            const difference =
              DatePrototypeGetTime(new Date(cert.valid_to)) -
              DatePrototypeGetTime(new Date(cert.valid_from));
            if (difference > 1000 * 60 * 60 * 24 * 14) return false; // No more than 14 days spec says.
            return true;
          },
        )
      )
        return true;
      return false;
    };
    const http2Options = {
      settings: {
        enableConnectProtocol: true,
        customSettings: {
          [SETTINGS_WT_INITIAL_MAX_DATA]: this.initialSessionFlowControlWindow, // SETTINGS_WT_INITIAL_MAX_DATA
          [SETTINGS_WT_INITIAL_MAX_STREAM_DATA_UNI]:
            this.initialStreamFlowControlWindow, // SETTINGS_WT_INITIAL_MAX_STREAM_DATA_UNI
          [SETTINGS_WT_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE]:
            this.initialStreamFlowControlWindow, // SETTINGS_WT_INITIAL_MAX_STREAM_DATA_BIDI
          [SETTINGS_WT_INITIAL_MAX_STREAMS_UNI]:
            this.initialUnidirectionalStreams, // SETTINGS_WT_INITIAL_MAX_STREAMS_UNI
          [SETTINGS_WT_INITIAL_MAX_STREAMS_BIDI]:
            this.initialBidirectionalStreams, // SETTINGS_WT_INITIAL_MAX_STREAMS_BIDI
        },
      },
      remoteCustomSettings: SETTINGS_WT_SET,
      localPort: this.localPort,
      // TODO: REMOVE BEFORE RELEASE; UNSAFE SETTING
      rejectUnauthorized: !this.serverCertificateHashes,
    };
    if (this.serverCertificateHashes)
      // @ts-ignore
      http2Options.checkServerIdentity = webTransportVerifier;

    // @ts-ignore
    this.clientInt = connect(
      'https://' + this.hostname + ':' + this.port,
      http2Options,
    );

    /** @type {NodeJS.Timeout|undefined} */
    let pingsender;

    this.clientInt.on('close', () => {
      if (pingsender) clearInterval(pingsender);
    });

    let authfail = false;
    this.clientInt.socket.on('secureConnect', () => {
      /** @type {import('node:tls').TLSSocket} */
      // @ts-ignore
      const oursocket = this.clientInt?.socket;
      if (!oursocket) {
        throw lazyWebTransportException('Can not get http2 TLSSocket', {
          source: 'session',
        });
      }
      // @ts-ignore
      if (!oursocket.authorized) {
        // Ok last hope we have hashes
        if (this.serverCertificateHashes) {
          if (
            !webTransportVerifier(this.hostname, oursocket.getPeerCertificate())
          ) {
            this.clientInt?.destroy(
              undefined,
              http2constants.NGHTTP2_REFUSED_STREAM,
            );
            log('Certificate hash does not match');
            authfail = true;
            this.jsobj.onClientConnected({
              success: false,
            });
          } else {
            oursocket.authorized = true;
          }
        } else {
          this.clientInt?.destroy(
            lazyWebTransportException('Certificate not authorized', {
              source: 'session',
            }),
            http2constants.NGHTTP2_REFUSED_STREAM,
          );
          authfail = true;
          log('Certificate not authorized');
          this.jsobj.onClientConnected({
            success: false,
          });
        }
      }
    });
    this.connected = false;

    this.clientInt.on('connect', (session, socket) => {
      if (!authfail) {
        this.connected = true;
        this.jsobj.onClientConnected({
          success: true,
        });
        let rtt = 100;
        let adjust = 1;
        // Ok we got a session and want to measure RTT
        const pingupdater = () => {
          if (this.clientInt && !this.clientInt.closed) {

            this.clientInt.ping((err, duration, payload) => {
              if (!err) {
                rtt = adjust * duration + (1 - adjust) * rtt;
                adjust = 0.2;
                // @ts-ignore
                this.clientInt.WTrtt = rtt;
              }
            });
          } else {
            clearInterval(pingsender);
            // @ts-ignore
            pingsender = undefined;
          }
        };
        pingsender = setInterval(pingupdater, 1000);
        pingupdater();
      }
    });
    this.clientInt.on('error', (error) => {
      log('http2 client error:', error);
      if (!this.connected && !authfail) {
        this.jsobj.onClientConnected({
          success: false,
        });
      }
    });
    this.clientInt.on('remoteSettings', (settings) => {
      if (
        settings.enableConnectProtocol &&
        Number(settings.customSettings[SETTINGS_WT_ENABLED]) === 1 &&
        this.clientInt
      ) {
        // if (settings.webtansportmaxsessions)
        {
          const retObj = {};
          this.jsobj.onClientWebTransportSupport(retObj);
        }
      }
    });
  }

  /**
   * @param {string} path
   */
  openWTSession(path) {
    if (!this.clientInt) {
      throw lazyWebTransportException('clientInt not present', {
        source: 'session',
      });
    }

    const requestOpts = {
      ':method': 'CONNECT',
      ':protocol': 'webtransport',
      ':scheme': 'https',
      ':path': path,
      'authority': this.hostname,
      'origin': this.hostname,
      'webtransport-init': createWebTransportInit({
        initialUnidirectionalStreams: this.initialUnidirectionalStreams,
        initialBidirectionalLocalStreams: this.initialBidirectionalStreams,
        initialBidirectionalRemoteStreams: this.initialBidirectionalStreams,
      }),
    };
    if (this.protocols.length > 0) {
      // @ts-ignore
      requestOpts['wt-available-protocols'] =
        '"' +
        ArrayPrototypeJoin(
          ArrayPrototypeMap(this.protocols, (/** @type {string} */ el) =>
            RegExpPrototypeSymbolReplace(
              /"/g,
              RegExpPrototypeSymbolReplace(/\\/g, el, '\\\\'),
              '\\"',
            ),
          ),
          '","',
        ) +
        '"';
    }

    const stream = this.clientInt.request(requestOpts);
    const remoteSettings = this.clientInt.remoteSettings;
    // @ts-ignore
    stream.on('response', (headers) => {
      if (headers[':status'] !== 200) {
        this.jsobj.onHttpWTSessionVisitor(undefined);
        return; // this is an error
      }
      let capsuleSession;
      try {
        capsuleSession = createCapsuleWebtransportSession({
          stream,
          isclient: true,
          streamFlowControlWindow: this.initialStreamFlowControlWindow,
          maxStreamFlowControlWindow: this.streamFlowControlWindowSizeLimit,
          shouldAutoTuneStreamReceiveWindow:
            this.streamShouldAutoTuneReceiveWindow,
          sessionFlowControlWindow: this.initialSessionFlowControlWindow,
          shouldAutoTuneSessionReceiveWindow:
            this.sessionShouldAutoTuneReceiveWindow,
          maxSessionFlowControlWindow: this.sessionFlowControlWindowSizeLimit,
          remoteSettings,
          headers,
        });
      } catch {
        stream.close(http2constants.NGHTTP2_PROTOCOL_ERROR);
        this.jsobj.onHttpWTSessionVisitor(undefined);
        return;
      }

      const retObj = {
        header: stream.sentHeaders,
        responseHeader: headers,
        control: capsuleSession,
        creator: capsuleSession,
        sendBudget: this.streamFlowControlWindowSizeLimit,
        reliable: true,
      };
      this.jsobj.onHttpWTSessionVisitor(retObj);
    });
    stream.on('error', () => {
      this.jsobj.onHttpWTSessionVisitor(undefined);
      this.closeClient();
    });
  }

  closeClient() {
    if (this.clientInt) {
      if (this.connected) this.clientInt.close();
      else this.clientInt.destroy();
    }
  }
}

module.exports = { Http2WebTransportClient };
