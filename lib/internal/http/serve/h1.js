'use strict';

// HTTP/1.x backend for the Fetch Server API, built on node:http.

const {
  ArrayPrototypePush,
  PromiseWithResolvers,
  RegExpPrototypeExec,
  SafeSet,
  StringPrototypeSplit,
  StringPrototypeToLowerCase,
} = primordials;

const { URL } = require('internal/url');

const {
  kEmptyObject,
} = require('internal/util');

const {
  createProtocolError,
  kConnectionReset,
  kGoaway,
} = require('internal/http/serve/errors');

const {
  NodeReadableReader,
} = require('internal/http/serve/node_reader');

const {
  isProhibitedTrailerName,
  listContains,
} = require('internal/http/serve/headers');

const {
  socketAddress,
  trimHTTPWhitespace,
  writeBatch,
} = require('internal/http/serve/util');

const kHopByHop = new SafeSet([
  'connection', 'keep-alive', 'proxy-connection', 'transfer-encoding',
]);
const kAbsoluteForm = /^[a-zA-Z][a-zA-Z0-9+.-]*:\/\//;
const kCloseOption = /(?:^|,)\s*close\s*(?:,|$)/i;

function noop() {}

function filterRequestTrailers(rawTrailers) {
  const list = [];
  for (let i = 0; i + 1 < rawTrailers.length; i += 2) {
    if (!isProhibitedTrailerName(rawTrailers[i])) {
      ArrayPrototypePush(list, [rawTrailers[i], rawTrailers[i + 1]]);
    }
  }
  return list;
}

/**
 * Builds the request header list from raw headers (Section 8.1).
 * @param {string[]} rawHeaders
 * @returns {Array<[string, string]>}
 */
function buildRequestHeaderList(rawHeaders) {
  // The connection options of the Connection header field, which are
  // removed as hop-by-hop fields, are rare enough to collect lazily.
  let removed = null;
  for (let i = 0; i + 1 < rawHeaders.length; i += 2) {
    if (StringPrototypeToLowerCase(rawHeaders[i]) === 'connection') {
      const options = StringPrototypeSplit(rawHeaders[i + 1], ',');
      for (let j = 0; j < options.length; j++) {
        const option = StringPrototypeToLowerCase(
          trimHTTPWhitespace(options[j]));
        if (option !== 'upgrade' && option !== 'te' && option !== '' &&
            !kHopByHop.has(option)) {
          removed ??= new SafeSet();
          removed.add(option);
        }
      }
    }
  }
  const list = [];
  for (let i = 0; i + 1 < rawHeaders.length; i += 2) {
    const lower = StringPrototypeToLowerCase(rawHeaders[i]);
    if (!kHopByHop.has(lower) && (removed === null || !removed.has(lower))) {
      ArrayPrototypePush(list, [rawHeaders[i], rawHeaders[i + 1]]);
    }
  }
  return list;
}

class H1Backend {
  req;
  res;
  socket;
  listener;
  kind;
  method;
  url;
  connectProtocol = null;
  // The stream that carries tunnel data for CONNECT and upgrades.
  #tunnelStream;
  #head;
  #reader = null;
  #headerList = null;
  #onClose = null;

  /**
   * @param {object} options
   * @param {import('http').IncomingMessage} options.req
   * @param {import('http').ServerResponse} options.res
   * @param {import('net').Socket} options.socket
   * @param {object} options.listener
   * @param {'fetch'|'connect'|'upgrade'} options.kind
   * @param {import('stream').Duplex} [options.tunnelStream]
   * @param {Buffer} [options.head]
   */
  constructor({ req, res, socket, listener, kind, tunnelStream, head }) {
    this.req = req;
    this.res = res;
    this.socket = socket;
    this.listener = listener;
    this.kind = kind;
    this.#tunnelStream = tunnelStream;
    this.#head = head;
    this.method = req.method;
    this.url = this.#computeUrl();
    res.strictContentLength = true;
  }

  get headerList() {
    this.#headerList ??= buildRequestHeaderList(this.req.rawHeaders);
    return this.#headerList;
  }

  get httpVersion() {
    return this.req.httpVersion === '1.0' ? '1.0' : '1.1';
  }

  get alpnProtocol() {
    const alpn = this.socket.alpnProtocol;
    return typeof alpn === 'string' && alpn !== '' ? alpn : 'http/1.1';
  }

  get encrypted() {
    return !!this.socket.encrypted;
  }

  get serverName() {
    const name = this.socket.servername;
    return typeof name === 'string' && name !== '' ? name : null;
  }

  remoteAddress() {
    const s = this.socket;
    return socketAddress(s.remoteAddress, s.remotePort, s.remoteFamily);
  }

  localAddress() {
    const s = this.socket;
    return socketAddress(s.localAddress, s.localPort, s.localFamily);
  }

  get hasBody() {
    const req = this.req;
    if (this.kind === 'connect') return false;
    return req.headers['transfer-encoding'] !== undefined ||
      (req.headers['content-length'] !== undefined &&
       req.headers['content-length'] !== '0');
  }

  #computeUrl() {
    const scheme = this.encrypted ? 'https' : 'http';
    const target = this.req.url;
    if (this.kind === 'connect') {
      return new URL(`${scheme}://${target}/`).href;
    }
    if (RegExpPrototypeExec(kAbsoluteForm, target) !== null) {
      return new URL(target).href;
    }
    let host = this.req.headers.host;
    if (host === undefined) {
      // HTTP/1.0 requests can lack a Host header field.
      const local = this.socket.localAddress;
      const port = this.socket.localPort;
      host = this.socket.localFamily === 'IPv6' ?
        `[${local}]:${port}` : `${local}:${port}`;
    }
    return new URL(`${scheme}://${host}${target}`).href;
  }

  /**
   * Associates the backend with its exchange and wires abort detection.
   * @param {import('./exchange').Exchange} exchange
   */
  attach(exchange) {
    const onClose = () => {
      if (exchange.terminal || exchange.tunnel !== null) return;
      if (exchange.state === 'committed' && this.res.writableFinished) {
        // The response was handed to the transport in full.
        exchange.complete();
        return;
      }
      exchange.abort(createProtocolError(
        this.listener.destroying ? kGoaway : kConnectionReset,
        'The connection was lost'));
    };
    this.res.on('error', noop);
    this.res.on('close', onClose);
    // The socket outlives the exchange on a persistent connection, so these
    // listeners are removed by detach() when the exchange ends.
    this.socket.on('close', onClose);
    this.socket.on('error', noop);
    this.#onClose = onClose;
    if (this.kind !== 'connect' && !this.hasBody) exchange.completeTrailers([]);
  }

  /**
   * Removes the listeners that attach() added to the socket. Called when the
   * exchange ends.
   */
  detach() {
    const onClose = this.#onClose;
    if (onClose === null) return;
    this.#onClose = null;
    this.socket.removeListener('close', onClose);
    this.socket.removeListener('error', noop);
  }

  readBody(exchange) {
    this.#reader ??= new NodeReadableReader(this.req, () => {
      exchange.completeTrailers(filterRequestTrailers(this.req.rawTrailers));
    });
    return this.#reader.read();
  }

  refuseBody() {
    // Node.js reads and discards the remainder of the body after the
    // response has been sent.
  }

  sendContinue(fields) {
    this.res.writeInformation(100, fields);
    this.res._sent100 = true;
  }

  sendInformational(status, fields) {
    this.res.writeInformation(status, fields);
  }

  deny() {
    // HTTP/1.1 has no stream reset: close the connection (Section 7.5).
    this.socket.destroy();
  }

  reset() {
    this.res.destroy();
    this.socket.destroy();
  }

  canSendTrailers(headerList) {
    return this.httpVersion === '1.1' &&
      !listContains(headerList, 'content-length');
  }

  respond(status, statusText, headerList,
          { hasBody, wantTrailers, contentLength }) {
    const res = this.res;
    const flat = [];
    let close = false;
    let upgrade = false;
    let hasAltSvc = false;
    let hasLength = false;
    for (let i = 0; i < headerList.length; i++) {
      const { 0: name, 1: value } = headerList[i];
      const lower = StringPrototypeToLowerCase(name);
      if (lower === 'connection') {
        if (RegExpPrototypeExec(kCloseOption, value) !== null) close = true;
        continue;
      }
      if (kHopByHop.has(lower)) continue;
      if (lower === 'upgrade') upgrade = true;
      if (lower === 'trailer' && !wantTrailers) continue;
      if (lower === 'alt-svc') hasAltSvc = true;
      if (lower === 'content-length') {
        if (status === 204) continue;
        hasLength = true;
      }
      ArrayPrototypePush(flat, name, value);
    }
    if (!hasLength && !wantTrailers && status !== 204 && status !== 304 &&
        this.req.method !== 'HEAD') {
      const length = hasBody ? contentLength : 0;
      if (length !== undefined) {
        ArrayPrototypePush(flat, 'Content-Length', `${length}`);
      }
    }
    if (upgrade) ArrayPrototypePush(flat, 'Connection', 'upgrade');
    const altSvc = this.listener.altSvc;
    if (typeof altSvc === 'string' && this.encrypted && !hasAltSvc) {
      ArrayPrototypePush(flat, 'Alt-Svc', altSvc);
    }
    if (close || this.listener.draining || this.kind !== 'fetch') {
      res.shouldKeepAlive = false;
    }
    res.writeHead(status, statusText === '' ? undefined : statusText, flat);
  }

  write(batch) {
    return writeBatch(this.res, batch);
  }

  /**
   * Ends the response.
   * @param {Array<[string, string]>|null} trailers
   * @param {Uint8Array|null} [data] The last data of the body.
   * @param {Function} [callback] Called once the response has been handed to
   *   the transport, instead of a promise being returned. If the connection
   *   is lost first, it is not called, and the exchange is aborted.
   * @returns {Promise<void>|undefined}
   */
  end(trailers, data = null, callback = undefined) {
    const res = this.res;
    if (trailers !== null && trailers.length > 0) {
      res.addTrailers(trailers);
    }
    let promise;
    if (callback === undefined) {
      ({ promise, resolve: callback } = PromiseWithResolvers());
    }
    if (data === null) res.end(callback);
    else res.end(data, callback);
    return promise;
  }

  /**
   * Performs the success response for a CONNECT or the upgrade handshake,
   * and returns the transport stream of the tunnel.
   * @returns {Promise<{ stream: import('stream').Duplex }>}
   */
  acceptTunnel(exchange, fields, protocol, status = 0) {
    const socket = this.socket;
    let head;
    if (this.kind === 'upgrade') {
      if (exchange.pending100) {
        exchange.pending100 = false;
        this.sendContinue([]);
      }
      head = 'HTTP/1.1 101 Switching Protocols\r\n' +
        `Upgrade: ${protocol}\r\nConnection: Upgrade\r\n`;
    } else {
      head = `HTTP/1.1 ${status || 200} Connection Established\r\n`;
    }
    for (let i = 0; i < fields.length; i++) {
      const lower = StringPrototypeToLowerCase(fields[i][0]);
      if (kHopByHop.has(lower) || lower === 'upgrade' ||
          lower === 'content-length') {
        continue;
      }
      head += `${fields[i][0]}: ${fields[i][1]}\r\n`;
    }
    head += '\r\n';
    // The legacy response object is no longer needed.
    this.res.detachSocket?.(socket);
    socket.write(head);
    const stream = this.#tunnelStream ?? socket;
    if (this.#head !== undefined && this.#head.length > 0) {
      stream.unshift(this.#head);
    }
    return { __proto__: kEmptyObject, stream, http2: false };
  }

  goaway() {}
}

module.exports = {
  H1Backend,
};
