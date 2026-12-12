'use strict';

// HTTP/1.x backend for the Fetch Server API. It drives the llhttp parser and
// the socket of each connection directly.

// Note: This is a placeholder implementation at this time. A decision would
// need to be made about exactly how to implement the H1 backend support.
// This is currently here only to support the early development of the serve
// API. It is expected that this implementation will be replaced or
// significantly modifed before serve exits experimental status.
//
// This intentionally avoids changing or using the existing http module
// API surface or internals at this time. This is not expected to be *the*
// implementation that actually ships in a non-experimental implementation.

const {
  ArrayPrototypePop,
  ArrayPrototypePush,
  ArrayPrototypeShift,
  MathFloor,
  MathMax,
  MathMin,
  NumberPrototypeToString,
  PromiseReject,
  PromiseResolve,
  PromiseWithResolvers,
  RegExpPrototypeExec,
  SafeSet,
  StringPrototypeSplit,
  StringPrototypeToLowerCase,
  TypedArrayPrototypeGetBuffer,
  TypedArrayPrototypeGetByteLength,
  TypedArrayPrototypeGetByteOffset,
  TypedArrayPrototypeSet,
  Uint8Array,
} = primordials;

const {
  HTTPParser,
  ConnectionsList,
  allMethods,
} = internalBinding('http_parser');

const { FastBuffer } = require('internal/buffer');
const { allocUnsafe } = require('buffer').Buffer;
const { URL } = require('internal/url');
const { kEmptyObject } = require('internal/util');
const { utcDateHeader } = require('internal/http');
const { calculateLenientFlags } = require('internal/http/common');
const { asciiEqualIgnoreCase } = require('internal/http/incoming');
const { setImmediate, clearInterval, setInterval } = require('timers');

const {
  codes: {
    ERR_HTTP_CONTENT_LENGTH_MISMATCH,
    ERR_STREAM_PREMATURE_CLOSE,
  },
} = require('internal/errors');

const {
  createProtocolError,
  kConnectionReset,
  kGoaway,
} = require('internal/http/serve/errors');

const {
  isProhibitedTrailerName,
  listContains,
} = require('internal/http/serve/headers');

const {
  requestUrl,
  socketAddress,
  trimHTTPWhitespace,
} = require('internal/http/serve/util');

let STATUS_CODES;
function statusText(status) {
  STATUS_CODES ??= require('internal/http/server').STATUS_CODES;
  return STATUS_CODES[status] ?? 'unknown';
}

const kOnMessageBegin = HTTPParser.kOnMessageBegin | 0;
const kOnHeaders = HTTPParser.kOnHeaders | 0;
const kOnHeadersComplete = HTTPParser.kOnHeadersComplete | 0;
const kOnBody = HTTPParser.kOnBody | 0;
const kOnMessageComplete = HTTPParser.kOnMessageComplete | 0;
const kOnExecute = HTTPParser.kOnExecute | 0;

// The same limit as node:http.
const kMaxHeaderPairs = 2000;
// Reading is paused while more request body than this waits to be read.
const kBodyHighWaterMark = 64 * 1024;
// Reading is paused while this many pipelined requests wait for responses.
const kMaxPipelined = 32;
// A response body of at most this many bytes is written together with the
// header block, in one buffer.
const kCoalesceLimit = 16 * 1024;
const kParserPoolSize = 1000;
const kDefaultIdleTimeout = 65_000;
// The connection stays open a little longer than advertised, so that the
// client closes it first.
const kKeepAliveTimeoutBuffer = 1000;
const kDefaultHeadersTimeout = 60_000;

const kHopByHop = new SafeSet([
  'connection', 'keep-alive', 'proxy-connection', 'transfer-encoding',
]);
const kAbsoluteForm = /^[a-zA-Z][a-zA-Z0-9+.-]*:\/\//;
const kCloseOption = /(?:^|,)\s*close\s*(?:,|$)/i;

// Response body framing.
const kFramingNone = 0;
const kFramingLength = 1;
const kFramingChunked = 2;
// Delimited by closing the connection.
const kFramingClose = 3;

// Header fields that the backend handles itself, classified by name.
const kFieldOther = 0;
const kFieldConnection = 1;
const kFieldHopByHop = 2;
const kFieldUpgrade = 3;
const kFieldTrailer = 4;
const kFieldAltSvc = 5;
const kFieldContentLength = 6;
const kFieldDate = 7;

function classifyField(name) {
  switch (name.length) {
    case 4:
      return asciiEqualIgnoreCase(name, 'date') ? kFieldDate : kFieldOther;
    case 7:
      if (asciiEqualIgnoreCase(name, 'upgrade')) return kFieldUpgrade;
      if (asciiEqualIgnoreCase(name, 'trailer')) return kFieldTrailer;
      if (asciiEqualIgnoreCase(name, 'alt-svc')) return kFieldAltSvc;
      return kFieldOther;
    case 10:
      if (asciiEqualIgnoreCase(name, 'connection')) return kFieldConnection;
      if (asciiEqualIgnoreCase(name, 'keep-alive')) return kFieldHopByHop;
      return kFieldOther;
    case 14:
      return asciiEqualIgnoreCase(name, 'content-length') ?
        kFieldContentLength : kFieldOther;
    case 16:
      return asciiEqualIgnoreCase(name, 'proxy-connection') ?
        kFieldHopByHop : kFieldOther;
    case 17:
      return asciiEqualIgnoreCase(name, 'transfer-encoding') ?
        kFieldHopByHop : kFieldOther;
    default:
      return kFieldOther;
  }
}

// Strips the Buffer prototype without copying.
function toUint8Array(chunk) {
  return new Uint8Array(TypedArrayPrototypeGetBuffer(chunk),
                        TypedArrayPrototypeGetByteOffset(chunk),
                        TypedArrayPrototypeGetByteLength(chunk));
}

function subarray(data, start) {
  return new FastBuffer(TypedArrayPrototypeGetBuffer(data),
                        TypedArrayPrototypeGetByteOffset(data) + start,
                        TypedArrayPrototypeGetByteLength(data) - start);
}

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
    if (asciiEqualIgnoreCase(rawHeaders[i], 'connection')) {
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
    const name = rawHeaders[i];
    const field = classifyField(name);
    if (field === kFieldConnection || field === kFieldHopByHop) continue;
    if (removed !== null && removed.has(StringPrototypeToLowerCase(name))) {
      continue;
    }
    ArrayPrototypePush(list, [name, rawHeaders[i + 1]]);
  }
  return list;
}

// =============================================================================
// Parsers
// =============================================================================

const parserPool = [];

function closeParser(parser) {
  parser.close();
}

function freeParser(parser) {
  parser[kOnMessageBegin] = null;
  parser[kOnHeaders] = null;
  parser[kOnHeadersComplete] = null;
  parser[kOnBody] = null;
  parser[kOnMessageComplete] = null;
  parser[kOnExecute] = null;
  parser.connection = null;
  parser.remove();
  parser.free();
  if (parserPool.length < kParserPoolSize) {
    ArrayPrototypePush(parserPool, parser);
  } else {
    setImmediate(closeParser, parser);
  }
}

// The parser calls these with itself as the receiver.

function parserOnMessageBegin() {
  this.connection.inMessage = true;
}

function parserOnHeaders(headers, url) {
  const connection = this.connection;
  const raw = connection.rawHeaders;
  for (let i = 0; i < headers.length; i++) {
    ArrayPrototypePush(raw, headers[i]);
  }
  connection.rawUrl += url;
}

function parserOnHeadersComplete(versionMajor, versionMinor, headers, method,
                                 url, statusCode, statusMessage, upgrade,
                                 shouldKeepAlive) {
  const connection = this.connection;
  if (headers === undefined) {
    headers = connection.rawHeaders;
    connection.rawHeaders = [];
  }
  if (url === undefined) {
    url = connection.rawUrl;
    connection.rawUrl = '';
  }
  connection.onHeadersComplete(versionMajor, versionMinor, headers,
                               allMethods[method], url, upgrade,
                               shouldKeepAlive);
  return 0;
}

function parserOnBody(chunk) {
  this.connection.parsing?.pushBody(chunk);
}

function parserOnMessageComplete() {
  this.connection.onMessageComplete();
}

function parserOnExecute(ret) {
  this.connection.afterExecute(ret, null);
}

// =============================================================================
// Backend
// =============================================================================

class H1Backend {
  socket;
  listener;
  /** @type {'fetch'|'connect'|'upgrade'} */
  kind = 'fetch';
  method;
  target;
  url = null;
  connectProtocol = null;
  keepAlive = true;
  expectContinue = false;
  // Header fields of the request that the connection looks at.
  host = undefined;
  expect = undefined;
  contentLength = undefined;
  transferEncoding = undefined;
  // The data after the head of a tunnel request, once parsed.
  tunnelHead = undefined;
  exchange = null;
  // Output that waits for the responses before this one.
  outBuffer = null;
  outEnded = false;
  outCallback = undefined;
  outWaiter = null;
  // The request body.
  bodyBuffered = 0;
  #body = [];
  #bodyDone = false;
  #bodyError = null;
  #bodyWaiter = null;
  #discard = false;
  #connection;
  #versionMinor;
  #rawHeaders;
  #headerList = null;
  // The response.
  #framing = kFramingNone;
  #declared = 0;
  #sent = 0;
  #head = null;
  #finished = false;

  constructor(connection, versionMajor, versionMinor, rawHeaders, method,
              target) {
    this.#connection = connection;
    this.socket = connection.socket;
    this.listener = connection.server.listener;
    this.#versionMinor = versionMajor === 1 ? versionMinor : 1;
    this.#rawHeaders = rawHeaders;
    this.method = method;
    this.target = target;
    for (let i = 0; i + 1 < rawHeaders.length; i += 2) {
      const name = rawHeaders[i];
      switch (name.length) {
        case 4:
          if (this.host === undefined && asciiEqualIgnoreCase(name, 'host')) {
            this.host = rawHeaders[i + 1];
          }
          break;
        case 6:
          if (asciiEqualIgnoreCase(name, 'expect')) {
            this.expect = rawHeaders[i + 1];
          }
          break;
        case 14:
          if (asciiEqualIgnoreCase(name, 'content-length')) {
            this.contentLength = rawHeaders[i + 1];
          }
          break;
        case 17:
          if (asciiEqualIgnoreCase(name, 'transfer-encoding')) {
            this.transferEncoding = rawHeaders[i + 1];
          }
          break;
      }
    }
  }

  get headerList() {
    this.#headerList ??= buildRequestHeaderList(this.#rawHeaders);
    return this.#headerList;
  }

  get httpVersion() {
    return this.#versionMinor === 0 ? '1.0' : '1.1';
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
    if (this.kind === 'connect') return false;
    return this.transferEncoding !== undefined ||
      (this.contentLength !== undefined && this.contentLength !== '0');
  }

  /**
   * Computes the request URL.
   * @returns {boolean} false if the request target is not valid.
   */
  prepare() {
    try {
      this.url = this.#computeUrl();
      return true;
    } catch {
      return false;
    }
  }

  #computeUrl() {
    const scheme = this.encrypted ? 'https' : 'http';
    const target = this.target;
    if (this.kind === 'connect') {
      return new URL(`${scheme}://${target}/`).href;
    }
    if (RegExpPrototypeExec(kAbsoluteForm, target) !== null) {
      return new URL(target).href;
    }
    let host = this.host;
    if (host === undefined) {
      // HTTP/1.0 requests can lack a Host header field.
      const s = this.socket;
      host = s.localFamily === 'IPv6' ?
        `[${s.localAddress}]:${s.localPort}` :
        `${s.localAddress}:${s.localPort}`;
    }
    return requestUrl(scheme, host, target);
  }

  /**
   * Associates the backend with its exchange.
   * @param {import('./exchange').Exchange} exchange
   */
  attach(exchange) {
    this.exchange = exchange;
    if (!this.hasBody) exchange.completeTrailers([]);
  }

  // The request body

  pushBody(chunk) {
    if (this.#discard) return;
    ArrayPrototypePush(this.#body, toUint8Array(chunk));
    this.bodyBuffered += TypedArrayPrototypeGetByteLength(chunk);
    if (this.#bodyWaiter !== null) {
      this.#wakeBody();
    } else if (this.bodyBuffered > kBodyHighWaterMark) {
      this.#connection.pause();
    }
  }

  completeBody(rawTrailers) {
    this.#bodyDone = true;
    this.exchange?.completeTrailers(filterRequestTrailers(rawTrailers));
    if (this.#bodyWaiter !== null) this.#wakeBody();
  }

  failBody(error) {
    if (this.#bodyDone || this.#bodyError !== null) return;
    this.#bodyError = error;
    const waiter = this.#bodyWaiter;
    if (waiter !== null) {
      this.#bodyWaiter = null;
      waiter.reject(error);
    }
  }

  #takeBody() {
    const batch = this.#body;
    this.#body = [];
    this.bodyBuffered = 0;
    this.#connection.maybeResume();
    return batch;
  }

  #wakeBody() {
    const waiter = this.#bodyWaiter;
    this.#bodyWaiter = null;
    waiter.resolve(this.#body.length > 0 ? this.#takeBody() : null);
  }

  readBody(exchange) {
    if (this.#body.length > 0) return PromiseResolve(this.#takeBody());
    if (this.#bodyDone) return PromiseResolve(null);
    if (this.#bodyError !== null) return PromiseReject(this.#bodyError);
    this.#bodyWaiter = PromiseWithResolvers();
    return this.#bodyWaiter.promise;
  }

  refuseBody() {
    // The rest of the body is read and discarded, so that the connection
    // can carry further requests.
    this.#discard = true;
    this.#body = [];
    this.bodyBuffered = 0;
    if (this.#bodyWaiter !== null) this.#wakeBody();
    this.#connection.maybeResume();
  }

  // Informational responses

  #writeInformational(status, text, fields) {
    let head = `HTTP/1.1 ${status} ${text}\r\n`;
    for (let i = 0; i < fields.length; i++) {
      head += `${fields[i][0]}: ${fields[i][1]}\r\n`;
    }
    this.#connection.writeFrom(this, `${head}\r\n`);
  }

  sendContinue(fields) {
    this.#writeInformational(100, 'Continue', fields);
  }

  sendInformational(status, fields) {
    this.#writeInformational(status, statusText(status), fields);
  }

  deny() {
    // HTTP/1.1 has no stream reset: close the connection (Section 7.5).
    this.socket.destroy();
  }

  reset() {
    this.socket.destroy();
  }

  canSendTrailers(headerList) {
    return this.#versionMinor === 1 &&
      !listContains(headerList, 'content-length');
  }

  #connectionFields(keepAlive) {
    return keepAlive ? this.#connection.server.keepAliveFields :
      'Connection: close\r\n';
  }

  /**
   * Sends a response without content that the server generates.
   * @param {number} status
   * @param {boolean} close Whether the connection closes after it.
   * @param {string} [fields] Further header lines.
   */
  respondSimple(status, close, fields = '') {
    const connection = this.#connection;
    const keepAlive = this.keepAlive && !close && !this.listener.draining;
    this.keepAlive = keepAlive;
    if (!keepAlive) connection.closing = true;
    // The request body is not needed.
    this.#discard = true;
    this.#body = [];
    this.bodyBuffered = 0;
    let head = `HTTP/1.1 ${status} ${statusText(status)}\r\n${fields}` +
      this.#connectionFields(keepAlive) + utcDateHeader();
    if (status !== 204 && status !== 304) head += 'Content-Length: 0\r\n';
    this.#finished = true;
    connection.writeFrom(this, `${head}\r\n`);
    connection.finishFrom(this);
  }

  respond(status, text, headerList, { hasBody, wantTrailers, contentLength }) {
    let head = `HTTP/1.1 ${status} ${text === '' ? statusText(status) : text}\r\n`;
    let close = false;
    let upgrade = false;
    let hasAltSvc = false;
    let hasDate = false;
    let declared = -1;
    for (let i = 0; i < headerList.length; i++) {
      const { 0: name, 1: value } = headerList[i];
      switch (classifyField(name)) {
        case kFieldConnection:
          if (RegExpPrototypeExec(kCloseOption, value) !== null) close = true;
          continue;
        case kFieldHopByHop:
          continue;
        case kFieldUpgrade:
          upgrade = true;
          break;
        case kFieldTrailer:
          if (!wantTrailers) continue;
          break;
        case kFieldAltSvc:
          hasAltSvc = true;
          break;
        case kFieldDate:
          hasDate = true;
          break;
        case kFieldContentLength:
          if (status === 204) continue;
          declared = +value;
          break;
      }
      head += `${name}: ${value}\r\n`;
    }
    let framing;
    if (this.method === 'HEAD' || status === 204 || status === 304) {
      framing = kFramingNone;
    } else if (declared >= 0) {
      framing = kFramingLength;
    } else if (wantTrailers) {
      framing = kFramingChunked;
      head += 'Transfer-Encoding: chunked\r\n';
    } else if (!hasBody) {
      framing = kFramingNone;
      head += 'Content-Length: 0\r\n';
    } else if (contentLength !== undefined) {
      framing = kFramingLength;
      declared = contentLength;
      head += `Content-Length: ${contentLength}\r\n`;
    } else if (this.#versionMinor === 1) {
      framing = kFramingChunked;
      head += 'Transfer-Encoding: chunked\r\n';
    } else {
      framing = kFramingClose;
    }
    this.#framing = framing;
    this.#declared = declared;
    const keepAlive = this.keepAlive && !close && framing !== kFramingClose &&
      !this.listener.draining;
    this.keepAlive = keepAlive;
    if (!keepAlive) this.#connection.closing = true;
    if (upgrade) {
      head += keepAlive ? 'Connection: upgrade\r\n' :
        'Connection: upgrade, close\r\n';
    } else {
      head += this.#connectionFields(keepAlive);
    }
    if (!hasDate) head += utcDateHeader();
    const altSvc = this.listener.altSvc;
    if (typeof altSvc === 'string' && !hasAltSvc && this.encrypted) {
      head += `Alt-Svc: ${altSvc}\r\n`;
    }
    // The header block is written with the first data of the body.
    this.#head = `${head}\r\n`;
  }

  #takeHead() {
    const head = this.#head;
    this.#head = null;
    return head;
  }

  #count(length) {
    this.#sent += length;
    if (this.#framing === kFramingLength && this.#sent > this.#declared) {
      throw new ERR_HTTP_CONTENT_LENGTH_MISMATCH(this.#sent, this.#declared);
    }
  }

  write(batch) {
    const connection = this.#connection;
    const head = this.#takeHead();
    let size = 0;
    if (this.#framing !== kFramingNone) {
      for (let i = 0; i < batch.length; i++) {
        size += TypedArrayPrototypeGetByteLength(batch[i]);
      }
    }
    if (size === 0) {
      if (head !== null) connection.writeFrom(this, head);
      return connection.writable(this);
    }
    this.#count(size);
    // The writes go out together.
    const socket = this.socket;
    socket.cork();
    if (head !== null) connection.writeFrom(this, head);
    const chunked = this.#framing === kFramingChunked;
    if (chunked) {
      connection.writeFrom(this, `${NumberPrototypeToString(size, 16)}\r\n`);
    }
    for (let i = 0; i < batch.length; i++) {
      connection.writeFrom(this, batch[i]);
    }
    if (chunked) connection.writeFrom(this, '\r\n');
    socket.uncork();
    return connection.writable(this);
  }

  #lost() {
    const exchange = this.exchange;
    if (exchange === null || exchange.terminal || exchange.tunnel !== null) {
      return;
    }
    exchange.abort(createProtocolError(
      this.listener.destroying ? kGoaway : kConnectionReset,
      'The connection was lost'));
  }

  onConnectionClosed() {
    this.failBody(new ERR_STREAM_PREMATURE_CLOSE());
    const exchange = this.exchange;
    if (exchange !== null && exchange.state === 'committed' &&
        this.#finished) {
      // The response was handed to the transport in full.
      exchange.complete();
      return;
    }
    this.#lost();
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
    const connection = this.#connection;
    const framing = this.#framing;
    let length = 0;
    if (data !== null && framing !== kFramingNone) {
      length = TypedArrayPrototypeGetByteLength(data);
      this.#count(length);
    }
    if (framing === kFramingLength && this.#sent !== this.#declared) {
      throw new ERR_HTTP_CONTENT_LENGTH_MISMATCH(this.#sent, this.#declared);
    }
    let promise;
    if (callback === undefined) {
      ({ promise, resolve: callback } = PromiseWithResolvers());
    }
    const onWritten = (err) => {
      if (err) {
        this.#lost();
      } else {
        this.#finished = true;
        callback();
      }
    };
    let head = this.#takeHead() ?? '';
    if (framing === kFramingChunked) {
      const socket = this.socket;
      socket.cork();
      if (length > 0) {
        connection.writeFrom(
          this, `${head}${NumberPrototypeToString(length, 16)}\r\n`);
        connection.writeFrom(this, data);
        head = '\r\n';
      }
      let last = `${head}0\r\n`;
      if (trailers !== null) {
        for (let i = 0; i < trailers.length; i++) {
          last += `${trailers[i][0]}: ${trailers[i][1]}\r\n`;
        }
      }
      connection.writeFrom(this, `${last}\r\n`, onWritten);
      socket.uncork();
    } else if (length === 0) {
      connection.writeFrom(this, head, onWritten);
    } else if (head === '') {
      connection.writeFrom(this, data, onWritten);
    } else if (length <= kCoalesceLimit) {
      const headLength = head.length;
      // From the buffer pool, as the limit is below half its size.
      const buffer = allocUnsafe(headLength + length);
      buffer.latin1Write(head, 0, headLength);
      TypedArrayPrototypeSet(buffer, data, headLength);
      connection.writeFrom(this, buffer, onWritten);
    } else {
      const socket = this.socket;
      socket.cork();
      connection.writeFrom(this, head);
      connection.writeFrom(this, data, onWritten);
      socket.uncork();
    }
    connection.finishFrom(this);
    return promise;
  }

  /**
   * Performs the success response for a CONNECT or the upgrade handshake,
   * and returns the transport stream of the tunnel.
   * @returns {{ stream: import('net').Socket, http2: false }}
   */
  acceptTunnel(exchange, fields, protocol, status = 0) {
    let head;
    if (this.kind === 'upgrade') {
      head = '';
      if (exchange.pending100) {
        exchange.pending100 = false;
        head = 'HTTP/1.1 100 Continue\r\n\r\n';
      }
      head += 'HTTP/1.1 101 Switching Protocols\r\n' +
        `Upgrade: ${protocol}\r\nConnection: Upgrade\r\n`;
    } else {
      head = `HTTP/1.1 ${status || 200} Connection Established\r\n`;
    }
    for (let i = 0; i < fields.length; i++) {
      const name = fields[i][0];
      const field = classifyField(name);
      if (field === kFieldConnection || field === kFieldHopByHop ||
          field === kFieldUpgrade || field === kFieldContentLength) {
        continue;
      }
      head += `${name}: ${fields[i][1]}\r\n`;
    }
    const socket = this.#connection.detach();
    socket.write(`${head}\r\n`, 'latin1');
    const tunnelHead = this.tunnelHead;
    if (tunnelHead !== null && tunnelHead !== undefined) {
      socket.unshift(tunnelHead);
    }
    return { __proto__: kEmptyObject, stream: socket, http2: false };
  }

  goaway() {}
}

// =============================================================================
// Connections
// =============================================================================

// A response that is not part of an exchange, such as the response to a
// request that could not be parsed. The connection closes after it.
class RawOutput {
  keepAlive = false;
  outBuffer;
  outEnded = true;
  outCallback = undefined;
  outWaiter = null;

  constructor(data) {
    this.outBuffer = [data];
  }

  onConnectionClosed() {}
}

class H1Connection {
  server;
  socket;
  parser;
  // The requests whose responses have not been written in full, in request
  // order. Only the first one writes to the socket; the others buffer.
  queue = [];
  // The request whose body is being received.
  parsing = null;
  // The head of a message that the parser passes in several parts, and the
  // trailers.
  rawHeaders = [];
  rawUrl = '';
  requests = 0;
  // A request is being received.
  inMessage = false;
  // No further requests are accepted.
  closing = false;
  // The socket was handed over to a tunnel.
  detached = false;
  closed = false;
  consumed = false;
  // Reading is paused for backpressure.
  paused = false;
  // Reading has stopped for good.
  stopped = false;
  idleTimer = false;
  // A CONNECT or upgrade request that takes over the socket once parsed.
  tunnel = null;
  // The parser stopped after an upgrade request that was declined.
  declinedUpgrade = false;
  #drainWaiters = null;
  #onData = null;
  #onEnd;
  #onClose;
  #onDrain;
  #onTimeout;

  constructor(server, socket) {
    this.server = server;
    this.socket = socket;
    this.#onEnd = () => this.#peerEnded();
    this.#onClose = () => this.#closed();
    this.#onDrain = () => this.#drained();
    this.#onTimeout = () => this.#timedOut();
    socket.on('end', this.#onEnd);
    socket.on('close', this.#onClose);
    socket.on('drain', this.#onDrain);
    socket.on('timeout', this.#onTimeout);

    const parser = ArrayPrototypePop(parserPool) ?? new HTTPParser();
    parser.initialize(HTTPParser.REQUEST, this, server.maxHeaderSize,
                      server.lenientFlags, server.connectionsList,
                      kMaxHeaderPairs);
    parser.connection = this;
    parser[kOnMessageBegin] = parserOnMessageBegin;
    parser[kOnHeaders] = parserOnHeaders;
    parser[kOnHeadersComplete] = parserOnHeadersComplete;
    parser[kOnBody] = parserOnBody;
    parser[kOnMessageComplete] = parserOnMessageComplete;
    this.parser = parser;

    const handle = socket._handle;
    if (handle?.isStreamBase && !handle._consumed) {
      handle._consumed = true;
      this.consumed = true;
      parser.consume(handle);
      parser[kOnExecute] = parserOnExecute;
    } else {
      this.#onData = (data) => this.execute(data);
      socket.on('data', this.#onData);
    }
  }

  /**
   * Parses data that was read from the socket.
   * @param {Buffer} data
   */
  execute(data) {
    const parser = this.parser;
    if (parser === null) return;
    this.afterExecute(parser.execute(data), data);
  }

  afterExecute(ret, data) {
    if (this.parser === null) return;
    if (typeof ret !== 'number') {
      this.#parseError(ret);
      return;
    }
    const tunnel = this.tunnel;
    if (tunnel !== null) {
      this.tunnel = null;
      this.#handOff(tunnel, data ?? this.parser.getCurrentBuffer(), ret);
      return;
    }
    if (this.closing) {
      this.#stopReading();
      return;
    }
    if (this.declinedUpgrade) {
      // Parse the rest of the data.
      this.declinedUpgrade = false;
      data ??= this.parser.getCurrentBuffer();
      if (ret < TypedArrayPrototypeGetByteLength(data)) {
        this.execute(subarray(data, ret));
      }
    }
  }

  onHeadersComplete(versionMajor, versionMinor, rawHeaders, method, target,
                    upgrade, keepAlive) {
    if (this.closing) {
      // A request after one that ends the connection is ignored.
      this.parsing = null;
      return;
    }
    if (this.idleTimer) {
      this.idleTimer = false;
      this.socket.setTimeout(0);
    }
    const server = this.server;
    const max = server.maxRequests;
    if (max > 0 && ++this.requests >= max) keepAlive = false;
    const backend = new H1Backend(this, versionMajor, versionMinor,
                                  rawHeaders, method, target);
    if (upgrade) {
      if (method === 'CONNECT') {
        backend.kind = 'connect';
      } else if (server.hasConnect && versionMinor === 1 && !backend.hasBody) {
        backend.kind = 'upgrade';
      } else {
        this.declinedUpgrade = true;
      }
    }
    if (backend.kind !== 'fetch') keepAlive = false;
    backend.keepAlive = keepAlive;
    if (!keepAlive) this.closing = true;
    ArrayPrototypePush(this.queue, backend);
    if (backend.hasBody) this.parsing = backend;

    if (this.queue.length >= kMaxPipelined || this.socket.writableNeedDrain) {
      this.pause();
    }

    if (versionMajor === 1 && versionMinor === 1) {
      if (backend.host === undefined) {
        backend.respondSimple(400, true);
        return;
      }
      const expect = backend.expect;
      if (expect !== undefined) {
        if (asciiEqualIgnoreCase(trimHTTPWhitespace(expect), '100-continue')) {
          backend.expectContinue = true;
        } else {
          backend.respondSimple(417, backend.hasBody);
          return;
        }
      }
    }
    if (backend.kind === 'fetch') {
      server.onRequest(backend);
    } else {
      // The socket is handed over once the parser has stopped.
      this.tunnel = backend;
    }
  }

  onMessageComplete() {
    this.inMessage = false;
    const backend = this.parsing;
    const trailers = this.rawHeaders;
    if (trailers.length > 0) this.rawHeaders = [];
    // The parser passes the target again with the trailers.
    this.rawUrl = '';
    if (backend === null) return;
    this.parsing = null;
    backend.completeBody(trailers);
    this.maybeResume();
  }

  #handOff(backend, data, consumed) {
    backend.tunnelHead = consumed < TypedArrayPrototypeGetByteLength(data) ?
      subarray(data, consumed) : null;
    this.#releaseParser();
    // Data that arrives from now on is buffered by the socket until the
    // tunnel reads it.
    this.socket.readableFlowing = null;
    if (this.paused) {
      this.paused = false;
      this.#readStart();
    }
    // Otherwise the request is dispatched once the responses before it have
    // been written.
    if (this.queue[0] === backend) this.server.onRequest(backend);
  }

  #releaseParser() {
    const parser = this.parser;
    if (parser === null) return;
    this.parser = null;
    if (this.consumed) {
      this.consumed = false;
      const handle = this.socket._handle;
      if (handle) handle._consumed = false;
      // The parser stays a listener of a closed stream until this.
      parser.unconsume();
    } else {
      this.socket.removeListener('data', this.#onData);
    }
    freeParser(parser);
  }

  #parseError(err) {
    if (this.closing && this.parsing === null) {
      // Data after a request that ends the connection.
      this.#stopReading();
      return;
    }
    this.closing = true;
    this.#stopReading();
    if (this.parsing !== null) {
      // The request body is incomplete.
      this.socket.destroy();
      return;
    }
    let status;
    switch (err.code) {
      case 'HPE_HEADER_OVERFLOW':
        status = 431;
        break;
      case 'HPE_CHUNK_EXTENSIONS_OVERFLOW':
        status = 413;
        break;
      default:
        status = 400;
    }
    this.#enqueueRaw(status);
  }

  // Queues a response without a body, after which the connection closes.
  #enqueueRaw(status) {
    const item = new RawOutput(
      `HTTP/1.1 ${status} ${statusText(status)}\r\n` +
      'Connection: close\r\nContent-Length: 0\r\n\r\n');
    ArrayPrototypePush(this.queue, item);
    if (this.queue[0] === item) this.#flushHead();
  }

  onHeadersTimeout() {
    if (this.closed || this.detached) return;
    if (this.queue.length === 0) {
      this.closing = true;
      this.#stopReading();
      this.#enqueueRaw(408);
    } else {
      this.socket.destroy();
    }
  }

  // Reading

  pause() {
    if (this.paused || this.stopped) return;
    this.paused = true;
    this.#readStop();
  }

  maybeResume() {
    if (!this.paused || this.stopped) return;
    const parsing = this.parsing;
    if ((parsing !== null && parsing.bodyBuffered > kBodyHighWaterMark) ||
        this.queue.length >= kMaxPipelined || this.socket.writableNeedDrain) {
      return;
    }
    this.paused = false;
    this.#readStart();
  }

  #stopReading() {
    if (this.stopped) return;
    this.stopped = true;
    if (!this.paused) this.#readStop();
  }

  #readStop() {
    const handle = this.socket._handle;
    if (this.consumed && handle) {
      handle.reading = false;
      handle.readStop();
    } else {
      this.socket.pause();
    }
  }

  #readStart() {
    const handle = this.socket._handle;
    if (this.consumed && handle) {
      if (!handle.reading) {
        handle.reading = true;
        handle.readStart();
      }
    } else {
      this.socket.resume();
    }
  }

  // Writing

  #write(chunk, callback) {
    const socket = this.socket;
    if (typeof chunk === 'string') {
      socket.write(chunk, 'latin1', callback);
    } else {
      socket.write(chunk, callback);
    }
  }

  /**
   * Writes chunk for item, or buffers it until the responses before item
   * have been written.
   * @param {object} item
   * @param {string|Uint8Array} chunk
   * @param {Function} [callback] Called once the chunk has been written.
   */
  writeFrom(item, chunk, callback) {
    if (this.closed) {
      if (callback !== undefined) callback(new ERR_STREAM_PREMATURE_CLOSE());
      return;
    }
    if (this.queue[0] === item) {
      this.#write(chunk, callback);
      return;
    }
    ArrayPrototypePush(item.outBuffer ??= [], chunk);
    if (callback !== undefined) item.outCallback = callback;
  }

  /**
   * Marks the output of item as complete.
   * @param {object} item
   */
  finishFrom(item) {
    item.outEnded = true;
    if (this.queue[0] === item) this.#advance();
  }

  /**
   * Returns a promise that resolves once item can write more.
   * @param {object} item
   * @returns {Promise<void>}
   */
  writable(item) {
    if (this.queue[0] !== item && !this.closed) {
      const { promise, resolve } = PromiseWithResolvers();
      item.outWaiter = resolve;
      return promise;
    }
    if (!this.socket.writableNeedDrain || this.closed) return PromiseResolve();
    const { promise, resolve } = PromiseWithResolvers();
    ArrayPrototypePush(this.#drainWaiters ??= [], resolve);
    return promise;
  }

  #wakeDrainWaiters() {
    const waiters = this.#drainWaiters;
    if (waiters === null) return;
    this.#drainWaiters = null;
    for (let i = 0; i < waiters.length; i++) waiters[i]();
  }

  #drained() {
    this.#wakeDrainWaiters();
    this.maybeResume();
  }

  // Writes the buffered output of the first item of the queue.
  #flushHead() {
    const item = this.queue[0];
    const buffer = item.outBuffer;
    if (buffer !== null) {
      item.outBuffer = null;
      const last = buffer.length - 1;
      const socket = this.socket;
      if (last > 0) socket.cork();
      for (let i = 0; i < last; i++) this.#write(buffer[i]);
      this.#write(buffer[last], item.outEnded ? item.outCallback : undefined);
      if (last > 0) socket.uncork();
    }
    const waiter = item.outWaiter;
    if (waiter !== null) {
      item.outWaiter = null;
      if (this.socket.writableNeedDrain) {
        ArrayPrototypePush(this.#drainWaiters ??= [], waiter);
      } else {
        waiter();
      }
    }
    if (item.outEnded) this.#advance();
  }

  // Removes the first item of the queue, which has written all its output.
  #advance() {
    const done = ArrayPrototypeShift(this.queue);
    if (!done.keepAlive || this.server.listener.draining ||
        (this.closing && this.queue.length === 0)) {
      this.#end();
      return;
    }
    const next = this.queue[0];
    if (next === undefined) {
      const idle = this.server.idleTimeout;
      if (idle > 0) {
        this.idleTimer = true;
        this.socket.setTimeout(idle + kKeepAliveTimeoutBuffer);
      }
    } else if (next.tunnelHead !== undefined) {
      // A tunnel request that waited for the responses before it.
      this.server.onRequest(next);
    } else {
      this.#flushHead();
    }
    this.maybeResume();
  }

  // Closes the connection once the output has been written.
  #end() {
    this.closing = true;
    this.#stopReading();
    const socket = this.socket;
    if (!socket.destroyed) socket.destroySoon();
  }

  closeIfIdle() {
    // A connection on which a request is arriving is left to finish it; the
    // request is then refused.
    if (this.queue.length === 0 && !this.inMessage) this.socket.destroy();
  }

  #peerEnded() {
    const parser = this.parser;
    if (parser !== null) {
      const ret = parser.finish();
      if (ret !== undefined && this.parsing !== null) {
        // The request body is incomplete.
        this.socket.destroy();
        return;
      }
    }
    // As with node:http, the end of the request side is taken as the client
    // having gone: responses in progress are not completed.
    this.#end();
  }

  #timedOut() {
    if (this.queue.length === 0) this.socket.destroy();
  }

  #closed() {
    this.closed = true;
    this.#releaseParser();
    const parsing = this.parsing;
    this.parsing = null;
    parsing?.failBody(new ERR_STREAM_PREMATURE_CLOSE());
    const queue = this.queue;
    this.queue = [];
    for (let i = 0; i < queue.length; i++) queue[i].onConnectionClosed();
    this.#wakeDrainWaiters();
    this.server.connections.delete(this);
  }

  /**
   * Gives the socket to a tunnel.
   * @returns {import('net').Socket}
   */
  detach() {
    this.detached = true;
    this.queue = [];
    const socket = this.socket;
    socket.removeListener('end', this.#onEnd);
    socket.removeListener('close', this.#onClose);
    socket.removeListener('drain', this.#onDrain);
    socket.removeListener('timeout', this.#onTimeout);
    if (this.idleTimer) {
      this.idleTimer = false;
      socket.setTimeout(0);
    }
    this.server.connections.delete(this);
    return socket;
  }
}

// =============================================================================
// Server
// =============================================================================

/**
 * The HTTP/1.x connections of a listener.
 */
class H1Server {
  listener;
  onRequest;
  hasConnect;
  maxHeaderSize;
  maxRequests;
  idleTimeout;
  headersTimeout;
  keepAliveFields;
  lenientFlags;
  connectionsList = new ConnectionsList();
  connections = new SafeSet();
  #interval = null;

  /**
   * @param {object} listener The listener internals.
   * @param {object} options
   * @param {(backend: H1Backend) => void} options.onRequest Called for each
   *   request once its head has been parsed, and for a CONNECT or upgrade
   *   request once the responses before it have been written.
   * @param {boolean} options.hasConnect
   * @param {number} [options.maxHeaderSize]
   * @param {number} [options.maxRequests]
   * @param {number} [options.idleTimeout]
   * @param {number} [options.headersTimeout]
   */
  constructor(listener, { onRequest, hasConnect, maxHeaderSize, maxRequests,
                          idleTimeout, headersTimeout }) {
    this.listener = listener;
    this.onRequest = onRequest;
    this.hasConnect = hasConnect;
    this.maxHeaderSize = maxHeaderSize || 0;
    this.maxRequests = maxRequests ?? 0;
    this.idleTimeout = idleTimeout ?? kDefaultIdleTimeout;
    this.headersTimeout = headersTimeout ?? kDefaultHeadersTimeout;
    this.lenientFlags = calculateLenientFlags();
    this.keepAliveFields = 'Connection: keep-alive\r\n';
    if (this.idleTimeout > 0) {
      this.keepAliveFields +=
        `Keep-Alive: timeout=${MathFloor(this.idleTimeout / 1000)}\r\n`;
    }
    const timeout = this.headersTimeout;
    if (timeout > 0) {
      this.#interval = setInterval(() => this.#checkHeadersTimeout(),
                                   MathMax(MathMin(timeout, 30_000), 100));
      this.#interval.unref();
    }
  }

  #checkHeadersTimeout() {
    const expired = this.connectionsList.expired(this.headersTimeout, 0);
    for (let i = 0; i < expired.length; i++) {
      expired[i].connection?.onHeadersTimeout();
    }
  }

  /**
   * Takes over a connection.
   * @param {import('net').Socket} socket
   * @param {Buffer} [data] Data that was read from the socket already.
   */
  connection(socket, data) {
    socket.setNoDelay(true);
    const connection = new H1Connection(this, socket);
    this.connections.add(connection);
    if (data !== undefined) {
      connection.execute(data);
      socket.resume();
    }
  }

  closeIdleConnections() {
    for (const connection of this.connections) connection.closeIfIdle();
  }

  close() {
    if (this.#interval !== null) {
      clearInterval(this.#interval);
      this.#interval = null;
    }
  }
}

module.exports = {
  H1Server,
};
