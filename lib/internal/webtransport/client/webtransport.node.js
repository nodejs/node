'use strict';

const {
  createWebTransportSession,
} = require('internal/webtransport/common/session');
const {
  WebTransportBase,
  kCreateClient,
  kStartUpConnection,
} = require('internal/webtransport/common/webtransportbase');
const {
  HttpClient,
  kSetSessionSetter,
  konInitialError,
} = require('internal/webtransport/common/client');
const { logger } = require('internal/webtransport/common/utils');
const { lazyWebTransportException } = require('internal/webtransport/common/error');
const { Http2WebTransportClient } = require('internal/webtransport/client/capsules/index');
const { Http3WebTransportClientNative } = require('internal/webtransport/client/http3native/index');

const log = logger(`webtransportnode(${process?.pid})`);

const nodeNativeLoaded = true;
const loadQuiche = async () => false;

// === SHARED WEBTRANSPORT CLIENT CODE ===

/**
 * @typedef {import('@fails-components/webtransport-common/internal').WebTransportSessionImpl} WebTransportSessionImpl
 * @typedef {import('@fails-components/webtransport-common').WebTransport} WebTransportInterface
 * @implements {WebTransportInterface}
 */
class WebTransport extends WebTransportBase {
  /**
   * @param {{client: HttpClient, sessionint: WebTransportSessionImpl, ourl: URL}} args
   */
  [kStartUpConnection]({ client, sessionint, ourl }) {
    const path = ourl.pathname + (ourl.search ?? '');
    client
      .handleConnection({ createTransport: true, path })
      .then(() => client.createWTSession(sessionint, path))
      .catch((error) => {
        if (client.transportIntSwitchToReliable) {
          log('Connecting to unreliable failed:', error);
          log('Now switching to reliable');
          client.transportIntSwitchToReliable();
          client
            .handleConnection({ createTransport: false, path })
            .then(() => client.createWTSession(sessionint, path))
            .catch((error) => {
              client.closeHookSession();
              sessionint[konInitialError](error);
            });
        } else {
          client.closeHookSession();
          sessionint[konInitialError](error);
        }
      });
  }

  static get supportsReliableOnly() {
    return true;
  }

  /**
   * @param {import('@fails-components/webtransport-common').HttpWebTransportInit} args
   * @returns {{sessionint: WebTransportSessionImpl, client: HttpClient}}
   */
  [kCreateClient](args) {
    const nodenativequic = !!args?.nodenativequic;
    if (nodenativequic && !nodeNativeLoaded) {
      throw lazyWebTransportException('Lib node native attempt did not end', {
        source: 'session',
      });
    }
    async function createUnreliableClient(/** @type {any} */ _client) {
      if (nodenativequic) {
        return new Http3WebTransportClientNative(args);
      }
      const {
        checkQuicheInit,
        Http3WebTransportClientSocket,
        Http3WebTransportClient,
      } = await loadQuiche();
      if (
        // @ts-ignore
        !args?.forceReliable
      ) {
        checkQuicheInit(args);
      }
      const socket = new Http3WebTransportClientSocket(args);
      const uclient = new Http3WebTransportClient(args);
      uclient.closeClientInt = uclient.closeClient;
      uclient.closeClient = socket.closeClient.bind(socket);
      socket.cobj = uclient;
      socket.jsobj = _client;
      uclient.socket = socket;
      socket.init();
      return uclient;
    };
    const client = new HttpClient({

      createReliableClient: function(client) {
        // @ts-ignore
        return new Http2WebTransportClient({ ...args });
      },
      createUnreliableClient,
      ...args,
    });
    const sessionint = createWebTransportSession({
      /* object: args.session, */
      datagramsReadableType: args.datagramsReadableType,
      anticipatedConcurrentIncomingUnidirectionalStreams:
        args.anticipatedConcurrentIncomingUnidirectionalStreams,
      anticipatedConcurrentIncomingBidirectionalStreams:
        args.anticipatedConcurrentIncomingBidirectionalStreams,
      onClientConnected: (evt) => client.onClientConnected(evt),
      sendBudget: args.sendBudget ?? 64 * 1024,
      onSessionSetter: (setter) => client[kSetSessionSetter](setter),
    });
    return { client, sessionint };
  }
}

module.exports = { WebTransport };
