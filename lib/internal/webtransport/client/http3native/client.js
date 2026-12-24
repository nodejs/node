// @ts-nocheck not helpful as long as we have no type definitions
'use strict';

const {
  ArrayBufferIsView,
  ArrayPrototypeJoin,
  ArrayPrototypeMap,
  ArrayPrototypeSome,
  Boolean,
  DataView,
  DataViewPrototypeGetBuffer,
  DataViewPrototypeGetByteLength,
  DataViewPrototypeGetByteOffset,
  Date,
  DatePrototypeGetTime,
  Number,
  NumberParseInt,
  Promise,
  PromisePrototypeThen,
  RegExpPrototypeSymbolReplace,
  StringPrototypeSplit,
  TypedArrayPrototypeGetBuffer,
  TypedArrayPrototypeGetByteLength,
  TypedArrayPrototypeGetByteOffset,
  Uint8Array,
} = primordials;

const { Buffer } = require('buffer');
const { connect } = require('internal/quic/quic');
const { isIP } = require('internal/net');
const {
  createCapsuleWebtransportSession,
} = require('internal/capsules/index');
const { logger } = require('internal/webtransport/common/utils');
const { lazyWebTransportException } = require('internal/webtransport/common/error');

// === SHARED WEBTRANSPORT CLIENT CODE ===

const log = logger(`webtransport:http3:native:client(${process?.pid})`);

class Http3WebTransportClientNative {
  /**
   * @param {import('@fails-components/webtransport-common').NativeClientOptions} args
   */
  constructor(args) {
    let port = args?.port;
    if (typeof port === 'undefined') port = 443;
    this.port = Number(port);
    this.hostname = args?.host || 'localhost';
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

    this.initialBidirectionalStreamsRemote =
      args?.initialBidirectionalReceiveStreams || 100;

    this.streamShouldAutoTuneReceiveWindow =
      args.streamShouldAutoTuneReceiveWindow || true;
    this.streamFlowControlWindowSizeLimit =
      args?.streamFlowControlWindowSizeLimit || 6 * 1024 * 1024;

    this.sessionShouldAutoTuneReceiveWindow =
      args.sessionShouldAutoTuneReceiveWindow || true;
    this.sessionFlowControlWindowSizeLimit =
      args?.sessionFlowControlWindowSizeLimit || 15 * 1024 * 1024;
    this.forceCapsules = Boolean(args?.forceCapsules);
    this.useCapsules = this.forceCapsules;
    /** @type {import('@fails-components/webtransport-common').HttpClient} */
    // @ts-ignore
    this.jsobj = undefined; // The transport will set this
  }

  createTransport() {
    // same as on http2
    const webTransportVerifier = (
      /**
       * @type {{
       *   fingerprint256: string;
       *   valid_from: string | number | Date;
       *   valid_to: string | number | Date;
       * }}
       */ cert,
    ) => {
      if (
        this.serverCertificateHashes &&
        ArrayPrototypeSome(this.serverCertificateHashes, (el) => {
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
        })
      )
        return true;
      return false;
    };
    const quicOptions = {
      alpn: 'h3', // it is the default,
      application: {
        enableConnectProtocol: true, // Needed to start a webtransport session
        enableDatagrams: !this.forceCapsules,
        enableWebtransport: !this.forceCapsules,
        maxStreamWindow: this.streamFlowControlWindowSizeLimit,
        maxWindow: this.sessionFlowControlWindowSizeLimit,
        // I am wondering, how certificates are verified.
      },
      transportParams: {
        initialMaxStreamDataBidiLocal: this.initialStreamFlowControlWindow,
        initialMaxStreamDataBidiRemote: this.initialStreamFlowControlWindow,
        initialMaxStreamDataUni: this.initialStreamFlowControlWindow,
        initialMaxData: this.sessionFlowControlWindowSizeLimit, // or something else
        initialMaxStreamsBidi: this.initialBidirectionalStreams,
        initialMaxStreamsUni: this.initialUnidirectionalStreams,
        maxDatagramFrameSize: 1200, // Required to start a webtransport session
      },
      verifyPeer: this.serverCertificateHashes ? 'manual' : 'auto',
    };
    if (!isIP(this.hostname)) {
      quicOptions.servername = this.hostname;
    }

    this.clientInt = connect(this.hostname + ':' + this.port, quicOptions);
    log('tried to connect to', this.hostname + ':' + this.port);
    PromisePrototypeThen(
      PromisePrototypeThen(this.clientInt, async (session) => {
        log('http3 client created');
        this.sessionInt = session;

        session.onsettings = (aopts) => {
          if (
            !this.forceCapsules &&
            aopts.enableConnectProtocol &&
            aopts.enableDatagrams &&
            aopts.enableWebtransport
          ) {
            this.useCapsules = false;
            this.jsobj.onClientWebTransportSupport({});
            session.onsettings = undefined;
          } else if (aopts.enableConnectProtocol) {
            this.useCapsules = true;
            this.jsobj.onClientWebTransportSupport({});
            session.onsettings = undefined;
          }
        };

        const openresult = await session.opened;
        log('session open result', openresult);
        if (this.serverCertificateHashes) {
          let certVerifiyFailed = true;
          if (openresult.validationErrorCode === 0) certVerifiyFailed = false;
          const peerCertificate = session.connection.peerCertificate;
          if (
            certVerifiyFailed &&
            this.serverCertificateHashes &&
            peerCertificate
          ) {
            try {
              if (webTransportVerifier(peerCertificate)) {
                log('certificateHash verified');
                certVerifiyFailed = false;
              }
            } catch (error) {
              log('webTransportVerifier failed', error);
            }
          }
          if (certVerifiyFailed) {
            session.destroy(
              lazyWebTransportException('Server certificate hashes validation failed', {
                source: 'session',
              }),
              { reason: 'cert invalid' },
            );
          }
        }
        log('http3 client connected');

        this.jsobj.onClientConnected({ success: true });
      }),
      undefined,
      (error) => {
        this.jsobj.onClientConnected({ success: false });
        log('http3 connection fail', error);
      },
    );
  }

  /**
   * @param {string} path
   */
  async openWTSession(path) {
    if (!this.clientInt) {
      throw lazyWebTransportException('clientInt not present', {
        source: 'session',
      });
    }
    if (!this.sessionInt) {
      throw lazyWebTransportException('sessionInt not present', {
        source: 'session',
      });
    }

    let headersReceivedResolve;
    const headersReceivedProm = new Promise((resolve) => {
      headersReceivedResolve = resolve;
    });

    try {
      const streamOpts = {
        onheaders(headers) {
          headersReceivedResolve(headers);
        },
      };
      if (!this.useCapsules) {
        streamOpts.body = '';
      }
      const stream = this.sessionInt.createBidirectionalStream(streamOpts);

      const sendHeadersOpts = {
        ':method': 'CONNECT',
        ':scheme': 'https',
        // This one depends on draft, draft14 says "webtransport", draft15 says "webtransport-h3"
        ':protocol': 'webtransport',
        ':path': path,
        ':authority': this.hostname + ':' + this.port,
      };
      if (this.useCapsules) {
        sendHeadersOpts['capsule-protocol'] = '?1';
      }
      if (this.protocols.length > 0) {
        // @ts-ignore
        sendHeadersOpts['wt-available-protocols'] =
          '"' +
          ArrayPrototypeJoin(
            ArrayPrototypeMap(this.protocols, (el) =>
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
      if (
        !stream.sendHeaders(
          sendHeadersOpts,
          this.useCapsules ? { terminal: false } : { webtransport: true },
        )
      ) {
        throw lazyWebTransportException('Sending headers failed', {
          source: 'session',
        });
      }
      const responseHeader = await headersReceivedProm;
      if (Number(responseHeader[':status']) !== 200) {
        this.jsobj.onHttpWTSessionVisitor(undefined);
        return; // this is an error
      }

      if (this.useCapsules) {
        const capsuleSession = createCapsuleWebtransportSession({
          stream,
          isclient: true,
          iswebsocket: false,
          streamFlowControlWindow: this.initialStreamFlowControlWindow,
          maxStreamFlowControlWindow: this.streamFlowControlWindowSizeLimit,
          shouldAutoTuneStreamReceiveWindow:
            this.streamShouldAutoTuneReceiveWindow,
          sessionFlowControlWindow: this.initialSessionFlowControlWindow,
          shouldAutoTuneSessionReceiveWindow:
            this.sessionShouldAutoTuneReceiveWindow,
          maxSessionFlowControlWindow: this.sessionFlowControlWindowSizeLimit,
          headers: responseHeader,
        });
        const retObj = {
          header: sendHeadersOpts,
          responseHeader,
          control: capsuleSession,
          creator: capsuleSession,
          reliable: true,
          sendBudget: this.initialStreamFlowControlWindow,
        };
        this.jsobj.onHttpWTSessionVisitor(retObj);
        return;
      }

      const retObj = {
        header: sendHeadersOpts,
        responseHeader,
        control: stream,
        creator: this.sessionInt,
        reliable: false,
        sendBudget: this.initialStreamFlowControlWindow,
      };
      this.jsobj.onHttpWTSessionVisitor(retObj);
    } catch (error) {
      log('Error creating sessionstream');
      throw error;
    }
  }

  closeClient() {}
}

module.exports = { Http3WebTransportClientNative };
