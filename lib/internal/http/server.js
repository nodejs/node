// Copyright Joyent, Inc. and other Node contributors.
//
// Permission is hereby granted, free of charge, to any person obtaining a
// copy of this software and associated documentation files (the
// "Software"), to deal in the Software without restriction, including
// without limitation the rights to use, copy, modify, merge, publish,
// distribute, sublicense, and/or sell copies of the Software, and to permit
// persons to whom the Software is furnished to do so, subject to the
// following conditions:
//
// The above copyright notice and this permission notice shall be included
// in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
// OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
// MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN
// NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
// DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
// OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
// USE OR OTHER DEALINGS IN THE SOFTWARE.

'use strict';

const {
  ArrayIsArray,
  Error,
  MathMin,
  NumberIsFinite,
  ObjectKeys,
  ObjectSetPrototypeOf,
  ReflectApply,
  Symbol,
  SymbolAsyncDispose,
  SymbolFor,
} = primordials;

const { Duplex } = require('stream');
const net = require('net');
const { kTimeoutRefreshDisabled } = require('internal/net');
const EE = require('events');
const assert = require('internal/assert');
const { isIPv6 } = require('internal/net');
const {
  parsers,
  freeParser,
  continueExpression,
  chunkExpression,
  kIncomingMessage,
  kSocket,
  HTTPParser,
  calculateLenientFlags,
  _checkInvalidHeaderChar: checkInvalidHeaderChar,
  prepareError,
} = require('internal/http/common');
const { ConnectionsList } = internalBinding('http_parser');
const timersBinding = internalBinding('timers');
const {
  kUniqueHeaders,
  parseUniqueHeadersOption,
  OutgoingMessage,
  validateHeaderName,
  validateHeaderValue,
} = require('internal/http/outgoing');
const {
  kOutHeaders,
  kNeedDrain,
  isTraceHTTPEnabled,
  traceBegin,
  traceEnd,
  getNextTraceEventId,
  setHttpParserOptions,
} = require('internal/http');
const {
  defaultTriggerAsyncIdScope,
  getOrSetAsyncId,
} = require('internal/async_hooks');
const {
  IncomingMessage,
  kDetachAbortSignal,
  kHeadersCount,
  asciiEqualIgnoreCase,
  getRawHeader,
} = require('internal/http/incoming');
const { MessageQueue } = require('internal/http/message_queue');
const {
  ConnResetException,
  codes: {
    ERR_HTTP_HEADERS_SENT,
    ERR_HTTP_INVALID_STATUS_CODE,
    ERR_HTTP_REQUEST_TIMEOUT,
    ERR_HTTP_SOCKET_ASSIGNED,
    ERR_HTTP_SOCKET_ENCODING,
    ERR_INVALID_ARG_VALUE,
    ERR_INVALID_CHAR,
    ERR_OUT_OF_RANGE,
  },
} = require('internal/errors');
const {
  assignFunctionName,
  deprecateInstantiation,
  kEmptyObject,
  promisify,
} = require('internal/util');
const {
  validateInteger,
  validateBoolean,
  validateLinkHeaderValue,
  validateObject,
  validateFunction,
} = require('internal/validators');
const Buffer = require('buffer').Buffer;
const {
  clearInterval,
  clearTimeout,
  setInterval,
  setTimeout,
} = require('timers');
const { TIMEOUT_MAX } = require('internal/timers');
let debug = require('internal/util/debuglog').debuglog('http', (fn) => {
  debug = fn;
});

const dc = require('diagnostics_channel');
const onRequestStartChannel = dc.channel('http.server.request.start');
const onResponseCreatedChannel = dc.channel('http.server.response.created');
const onResponseFinishChannel = dc.channel('http.server.response.finish');

const kServerResponse = Symbol('ServerResponse');
const kServerResponseStatistics = Symbol('ServerResponseStatistics');
const kUpgradeStream = Symbol('UpgradeStream');
const kSendingHeadersEmitted = Symbol('SendingHeadersEmitted');

const kOptimizeEmptyRequests = Symbol('OptimizeEmptyRequestsOption');
const kConnectionState = Symbol('ConnectionState');
const kCloseCount = Symbol('CloseCount');
const kParserExecuting = Symbol('kParserExecuting');
const kParserDeferred = Symbol('kParserDeferred');
const kResponseOptions = Symbol('ResponseOptions');

// The number of requests on a connection for which the response has not been
// finished, from which on no more of them are read. Requests that were already
// read are still processed, so it can be exceeded by as many as fit in a single
// read. Clients that use pipelining send far less than this at a time.
//
// This has to be more than one: the body of the last request is not read either
// while reading is paused, so there has to be an earlier one that can finish.
const kMaxPendingRequests = 128;

const statusLineCache = [];

const {
  hasObserver,
  startPerf,
  stopPerf,
} = require('internal/perf/observe');

const STATUS_CODES = {
  100: 'Continue',                   // RFC 7231 6.2.1
  101: 'Switching Protocols',        // RFC 7231 6.2.2
  102: 'Processing',                 // RFC 2518 10.1 (obsoleted by RFC 4918)
  103: 'Early Hints',                // RFC 8297 2
  200: 'OK',                         // RFC 7231 6.3.1
  201: 'Created',                    // RFC 7231 6.3.2
  202: 'Accepted',                   // RFC 7231 6.3.3
  203: 'Non-Authoritative Information', // RFC 7231 6.3.4
  204: 'No Content',                 // RFC 7231 6.3.5
  205: 'Reset Content',              // RFC 7231 6.3.6
  206: 'Partial Content',            // RFC 7233 4.1
  207: 'Multi-Status',               // RFC 4918 11.1
  208: 'Already Reported',           // RFC 5842 7.1
  226: 'IM Used',                    // RFC 3229 10.4.1
  300: 'Multiple Choices',           // RFC 7231 6.4.1
  301: 'Moved Permanently',          // RFC 7231 6.4.2
  302: 'Found',                      // RFC 7231 6.4.3
  303: 'See Other',                  // RFC 7231 6.4.4
  304: 'Not Modified',               // RFC 7232 4.1
  305: 'Use Proxy',                  // RFC 7231 6.4.5
  307: 'Temporary Redirect',         // RFC 7231 6.4.7
  308: 'Permanent Redirect',         // RFC 7238 3
  400: 'Bad Request',                // RFC 7231 6.5.1
  401: 'Unauthorized',               // RFC 7235 3.1
  402: 'Payment Required',           // RFC 7231 6.5.2
  403: 'Forbidden',                  // RFC 7231 6.5.3
  404: 'Not Found',                  // RFC 7231 6.5.4
  405: 'Method Not Allowed',         // RFC 7231 6.5.5
  406: 'Not Acceptable',             // RFC 7231 6.5.6
  407: 'Proxy Authentication Required', // RFC 7235 3.2
  408: 'Request Timeout',            // RFC 7231 6.5.7
  409: 'Conflict',                   // RFC 7231 6.5.8
  410: 'Gone',                       // RFC 7231 6.5.9
  411: 'Length Required',            // RFC 7231 6.5.10
  412: 'Precondition Failed',        // RFC 7232 4.2
  413: 'Payload Too Large',          // RFC 7231 6.5.11
  414: 'URI Too Long',               // RFC 7231 6.5.12
  415: 'Unsupported Media Type',     // RFC 7231 6.5.13
  416: 'Range Not Satisfiable',      // RFC 7233 4.4
  417: 'Expectation Failed',         // RFC 7231 6.5.14
  418: 'I\'m a Teapot',              // RFC 7168 2.3.3
  421: 'Misdirected Request',        // RFC 7540 9.1.2
  422: 'Unprocessable Entity',       // RFC 4918 11.2
  423: 'Locked',                     // RFC 4918 11.3
  424: 'Failed Dependency',          // RFC 4918 11.4
  425: 'Too Early',                  // RFC 8470 5.2
  426: 'Upgrade Required',           // RFC 2817 and RFC 7231 6.5.15
  428: 'Precondition Required',      // RFC 6585 3
  429: 'Too Many Requests',          // RFC 6585 4
  431: 'Request Header Fields Too Large', // RFC 6585 5
  451: 'Unavailable For Legal Reasons', // RFC 7725 3
  500: 'Internal Server Error',      // RFC 7231 6.6.1
  501: 'Not Implemented',            // RFC 7231 6.6.2
  502: 'Bad Gateway',                // RFC 7231 6.6.3
  503: 'Service Unavailable',        // RFC 7231 6.6.4
  504: 'Gateway Timeout',            // RFC 7231 6.6.5
  505: 'HTTP Version Not Supported', // RFC 7231 6.6.6
  506: 'Variant Also Negotiates',    // RFC 2295 8.1
  507: 'Insufficient Storage',       // RFC 4918 11.5
  508: 'Loop Detected',              // RFC 5842 7.2
  509: 'Bandwidth Limit Exceeded',
  510: 'Not Extended',               // RFC 2774 7
  511: 'Network Authentication Required', // RFC 6585 6
};

const kOnMessageBegin = HTTPParser.kOnMessageBegin | 0;
const kOnExecute = HTTPParser.kOnExecute | 0;
const kOnTimeout = HTTPParser.kOnTimeout | 0;
const HPE_PAUSED = HTTPParser.HPE_PAUSED | 0;

const kConnections = Symbol('http.server.connections');
const kConnectionsCheckingInterval = Symbol('http.server.connectionsCheckingInterval');
const kCloseTimeout = Symbol('http.server.closeTimeout');
const kCloseDeadline = Symbol('http.server.closeDeadline');

const HTTP_SERVER_TRACE_EVENT_NAME = 'http.server.request';

class HTTPServerAsyncResource {
  constructor(type, socket) {
    this.type = type;
    this.socket = socket;
  }
}

function ServerResponse(req, options) {
  if (!(this instanceof ServerResponse)) {
    return deprecateInstantiation(ServerResponse, 'DEP0195', req, options);
  }

  OutgoingMessage.call(this, options);

  if (req.method === 'HEAD') this._hasBody = false;

  this.req = req;
  this.sendDate = true;
  this._sent100 = false;
  this._expect_continue = false;
  // Guards the one-shot 'sendingHeaders' emit against re-entrancy.
  this[kSendingHeadersEmitted] = false;

  if (req.httpVersionMajor < 1 || req.httpVersionMinor < 1) {
    this.useChunkedEncodingByDefault =
      chunkExpression.test(getRawHeader(req, 'te', true));
    this.shouldKeepAlive = false;
  }

  if (hasObserver('http')) {
    startPerf(this, kServerResponseStatistics, {
      type: 'http',
      name: 'HttpRequest',
      detail: {
        req: {
          method: req.method,
          url: req.url,
          headers: req.headers,
        },
      },
    });
  }
  if (isTraceHTTPEnabled()) {
    this._traceEventId = getNextTraceEventId();
    traceBegin(HTTP_SERVER_TRACE_EVENT_NAME, this._traceEventId);
  }
  if (onResponseCreatedChannel.hasSubscribers) {
    onResponseCreatedChannel.publish({
      request: req,
      response: this,
    });
  }
}
ObjectSetPrototypeOf(ServerResponse.prototype, OutgoingMessage.prototype);
ObjectSetPrototypeOf(ServerResponse, OutgoingMessage);

ServerResponse.prototype._finish = function _finish() {
  if (this[kServerResponseStatistics] && hasObserver('http')) {
    stopPerf(this, kServerResponseStatistics, {
      detail: {
        res: {
          statusCode: this.statusCode,
          statusMessage: this.statusMessage,
          headers: typeof this.getHeaders === 'function' ? this.getHeaders() : {},
        },
      },
    });
  }
  OutgoingMessage.prototype._finish.call(this);
  if (isTraceHTTPEnabled() && typeof this._traceEventId === 'number') {
    const data = {
      url: this.req?.url,
      statusCode: this.statusCode,
    };
    traceEnd(HTTP_SERVER_TRACE_EVENT_NAME, this._traceEventId, data);
  }
};


ServerResponse.prototype.statusCode = 200;
ServerResponse.prototype.statusMessage = undefined;

function onServerResponseClose() {
  // EventEmitter.emit makes a copy of the 'close' listeners array before
  // calling the listeners. detachSocket() unregisters onServerResponseClose
  // but if detachSocket() is called, directly or indirectly, by a 'close'
  // listener, onServerResponseClose is still in that copy of the listeners
  // array. That is, in the example below, b still gets called even though
  // it's been removed by a:
  //
  //   const EventEmitter = require('events');
  //   const obj = new EventEmitter();
  //   obj.on('event', a);
  //   obj.on('event', b);
  //   function a() { obj.removeListener('event', b) }
  //   function b() { throw "BAM!" }
  //   obj.emit('event');  // throws
  //
  // Ergo, we need to deal with stale 'close' events and handle the case
  // where the ServerResponse object has already been deconstructed.
  // Fortunately, that requires only a single if check. :-)
  if (this._httpMessage) {
    emitCloseNT(this._httpMessage);
  }
}

ServerResponse.prototype.assignSocket = function assignSocket(socket) {
  if (socket._httpMessage) {
    throw new ERR_HTTP_SOCKET_ASSIGNED();
  }
  socket._httpMessage = this;
  socket.on('close', onServerResponseClose);
  this.socket = socket;
  this.emit('socket', socket);
  this._flush();
};

ServerResponse.prototype.detachSocket = function detachSocket(socket) {
  assert(socket._httpMessage === this);
  socket.removeListener('close', onServerResponseClose);
  socket._httpMessage = null;
  this.socket = null;
};

ServerResponse.prototype.writeInformation = function writeInformation(
  statusCode, headers, cb) {
  if (this._header) {
    throw new ERR_HTTP_HEADERS_SENT('write');
  }

  validateInteger(statusCode, 'statusCode', 100, 199);
  if (statusCode === 101) {
    throw new ERR_HTTP_INVALID_STATUS_CODE(statusCode);
  }

  const statusMessage = STATUS_CODES[statusCode] || 'unknown';
  let head = `HTTP/1.1 ${statusCode} ${statusMessage}\r\n`;

  const lenient = this._isLenientHeaderValidation();
  if (headers !== undefined && headers !== null) {
    if (ArrayIsArray(headers)) {
      if (headers.length && ArrayIsArray(headers[0])) {
        for (let i = 0; i < headers.length; i++) {
          const entry = headers[i];
          head += processInformationHeader(entry[0], entry[1], lenient);
        }
      } else {
        if (headers.length % 2 !== 0) {
          throw new ERR_INVALID_ARG_VALUE('headers', headers);
        }
        for (let i = 0; i < headers.length; i += 2) {
          head += processInformationHeader(headers[i], headers[i + 1], lenient);
        }
      }
    } else {
      validateObject(headers, 'headers');
      const keys = ObjectKeys(headers);
      for (let i = 0; i < keys.length; i++) {
        const key = keys[i];
        head += processInformationHeader(key, headers[key], lenient);
      }
    }
  }

  head += '\r\n';

  return this._writeRaw(head, 'ascii', cb);
};

function processInformationHeader(name, value, lenient) {
  validateHeaderName(name);
  validateHeaderValue(name, value, lenient);
  return `${name}: ${value}\r\n`;
}

ServerResponse.prototype.writeContinue = function writeContinue(cb) {
  this.writeInformation(100, null, cb);
  this._sent100 = true;
};

ServerResponse.prototype.writeProcessing = function writeProcessing(cb) {
  this.writeInformation(102, null, cb);
};

ServerResponse.prototype.writeEarlyHints = function writeEarlyHints(hints, cb) {
  validateObject(hints, 'hints');

  if (hints.link === null || hints.link === undefined) {
    return;
  }

  const link = validateLinkHeaderValue(hints.link);

  if (link.length === 0) {
    return;
  }

  if (checkInvalidHeaderChar(link)) {
    throw new ERR_INVALID_CHAR('header content', 'Link');
  }

  const headers = { __proto__: null, Link: link };
  const keys = ObjectKeys(hints);
  for (let i = 0; i < keys.length; i++) {
    const key = keys[i];
    if (key !== 'link') {
      headers[key] = hints[key];
    }
  }

  this.writeInformation(103, headers, cb);
};

ServerResponse.prototype._implicitHeader = function _implicitHeader() {
  this.writeHead(this.statusCode);
};

ServerResponse.prototype.writeHead = writeHead;
function writeHead(statusCode, reason, obj) {

  if (this._header) {
    throw new ERR_HTTP_HEADERS_SENT('write');
  }

  const originalStatusCode = statusCode;

  statusCode |= 0;
  if (statusCode < 100 || statusCode > 999) {
    throw new ERR_HTTP_INVALID_STATUS_CODE(originalStatusCode);
  }


  const hasExplicitReason = typeof reason === 'string';
  if (hasExplicitReason) {
    // writeHead(statusCode, reasonPhrase[, headers])
    this.statusMessage = reason;
  } else {
    // writeHead(statusCode[, headers])
    obj ??= reason;
  }
  this.statusCode = statusCode;

  // With a 'sendingHeaders' listener, always materialize kOutHeaders (including
  // inline writeHead() headers) so the listener sees one mutable header view.
  const hasHeadersListeners = this.listenerCount('sendingHeaders') > 0;
  const useOutHeaders = this[kOutHeaders] != null || hasHeadersListeners;

  if (useOutHeaders) {
    // Slow-case: when progressive API and header fields are passed.
    let k;
    if (ArrayIsArray(obj)) {
      if (obj.length % 2 !== 0) {
        throw new ERR_INVALID_ARG_VALUE('headers', obj);
      }

      // Headers in obj should override previous headers but still
      // allow explicit duplicates. To do so, we first remove any
      // existing conflicts, then use appendHeader.

      for (let n = 0; n < obj.length; n += 2) {
        k = obj[n + 0];
        this.removeHeader(k);
      }

      for (let n = 0; n < obj.length; n += 2) {
        k = obj[n + 0];
        if (!k) continue;
        const value = obj[n + 1];
        // Appending duplicate fields must not mutate caller-owned arrays.
        this.appendHeader(k, ArrayIsArray(value) ? value.slice() : value);
      }
    } else if (obj) {
      const keys = ObjectKeys(obj);
      // Preserve duplicate fields when only the listener requires headers to
      // be cached. Existing cached headers retain their overwrite semantics.
      const appendHeaders = !this[kOutHeaders];
      // Retain for(;;) loop for performance reasons
      // Refs: https://github.com/nodejs/node/pull/30958
      for (let i = 0; i < keys.length; i++) {
        k = keys[i];
        if (!k) continue;
        const value = obj[k];
        if (appendHeaders) {
          // Appending duplicate fields must not mutate caller-owned arrays.
          this.appendHeader(k, ArrayIsArray(value) ? value.slice() : value);
        } else {
          this.setHeader(k, value);
        }
      }
    }
  }

  // Pre-serialization hook, reached by every path (writeHead(), implicit
  // headers, flushHeaders()): listeners run synchronously right before the
  // status line and headers are serialized and may still mutate them.
  if (hasHeadersListeners && !this[kSendingHeadersEmitted]) {
    // Clear an implicit empty reason so a listener can explicitly set one.
    if (!hasExplicitReason && this.statusMessage === '') {
      this.statusMessage = undefined;
    }
    this[kSendingHeadersEmitted] = true;
    this.emit('sendingHeaders');

    // A listener that flushed the headers itself re-entered writeHead(); the
    // guard stops a re-emit, but serializing again would double the header
    // block, so fail like a second writeHead() call.
    if (this._header) {
      throw new ERR_HTTP_HEADERS_SENT('write');
    }

    // Re-read state; `res.statusCode` isn't validated on assignment.
    statusCode = this.statusCode | 0;
    if (statusCode < 100 || statusCode > 999) {
      throw new ERR_HTTP_INVALID_STATUS_CODE(statusCode);
    }
  }

  // Default from the final status code, preserving empty reasons explicitly
  // supplied to writeHead() or chosen after 'sendingHeaders' started.
  if (!hasExplicitReason && !this.statusMessage &&
      (this.statusMessage !== '' || !this[kSendingHeadersEmitted])) {
    this.statusMessage = STATUS_CODES[statusCode] || 'unknown';
  }

  let statusLine;
  if (this.statusMessage === STATUS_CODES[statusCode]) {
    // Default reason phrases contain no invalid characters and are shared
    // across responses: cache the whole status line.
    statusLine = statusLineCache[statusCode] ??=
      `HTTP/1.1 ${statusCode} ${this.statusMessage}\r\n`;
  } else {
    if (checkInvalidHeaderChar(this.statusMessage))
      throw new ERR_INVALID_CHAR('statusMessage');

    statusLine = `HTTP/1.1 ${statusCode} ${this.statusMessage}\r\n`;
  }

  if (statusCode === 204 || statusCode === 304 ||
      (statusCode >= 100 && statusCode <= 199)) {
    // RFC 2616, 10.2.5:
    // The 204 response MUST NOT include a message-body, and thus is always
    // terminated by the first empty line after the header fields.
    // RFC 2616, 10.3.5:
    // The 304 response MUST NOT contain a message-body, and thus is always
    // terminated by the first empty line after the header fields.
    // RFC 2616, 10.1 Informational 1xx:
    // This class of status code indicates a provisional response,
    // consisting only of the Status-Line and optional headers, and is
    // terminated by an empty line.
    this._hasBody = false;
  }

  // Don't keep alive connections where the client expects 100 Continue
  // but we sent a final status; they may put extra bytes on the wire.
  if (this._expect_continue && !this._sent100) {
    this.shouldKeepAlive = false;
  }

  // The last response of a connection whose server is closing must not
  // advertise keep-alive: the connection closes once it is done.
  const state = this[kConnectionState];
  if (state !== undefined && isClosing(state) && isLastResponse(this, state)) {
    this.shouldKeepAlive = false;
  }

  const outHeaders = useOutHeaders ?
    this[kOutHeaders] :
    (obj !== undefined ? obj : (this[kOutHeaders] ?? undefined));
  this._storeHeader(statusLine, outHeaders);

  return this;
}

function storeHTTPOptions(options) {
  // How many times `close()` was called, see isClosing().
  this[kCloseCount] = 0;
  this[kIncomingMessage] = options.IncomingMessage || IncomingMessage;
  this[kServerResponse] = options.ServerResponse || ServerResponse;

  const maxHeaderSize = options.maxHeaderSize;
  if (maxHeaderSize !== undefined)
    validateInteger(maxHeaderSize, 'maxHeaderSize', 0);
  this.maxHeaderSize = maxHeaderSize;

  const optimizeEmptyRequests = options.optimizeEmptyRequests;
  if (optimizeEmptyRequests !== undefined)
    validateBoolean(optimizeEmptyRequests, 'options.optimizeEmptyRequests');
  this[kOptimizeEmptyRequests] = optimizeEmptyRequests || false;

  setHttpParserOptions(this, options);

  const requestTimeout = options.requestTimeout;
  if (requestTimeout !== undefined) {
    validateInteger(requestTimeout, 'requestTimeout', 0);
    this.requestTimeout = requestTimeout;
  } else {
    this.requestTimeout = 300_000; // 5 minutes
  }

  const headersTimeout = options.headersTimeout;
  if (headersTimeout !== undefined) {
    validateInteger(headersTimeout, 'headersTimeout', 0);
    this.headersTimeout = headersTimeout;
  } else {
    this.headersTimeout = MathMin(60_000, this.requestTimeout); // Minimum between 60 seconds or requestTimeout
  }

  if (this.requestTimeout > 0 && this.headersTimeout > 0 && this.headersTimeout > this.requestTimeout) {
    throw new ERR_OUT_OF_RANGE('headersTimeout', '<= requestTimeout', headersTimeout);
  }

  const keepAliveTimeout = options.keepAliveTimeout;
  if (keepAliveTimeout !== undefined) {
    validateInteger(keepAliveTimeout, 'keepAliveTimeout', 0);
    this.keepAliveTimeout = keepAliveTimeout;
  } else {
    this.keepAliveTimeout = 65_000; // 65 seconds;
  }

  const keepAliveTimeoutBuffer = options.keepAliveTimeoutBuffer;
  if (keepAliveTimeoutBuffer !== undefined) {
    validateInteger(keepAliveTimeoutBuffer, 'keepAliveTimeoutBuffer', 0);
    this.keepAliveTimeoutBuffer = keepAliveTimeoutBuffer;
  } else {
    this.keepAliveTimeoutBuffer = 1000;
  }

  const connectionsCheckingInterval = options.connectionsCheckingInterval;
  if (connectionsCheckingInterval !== undefined) {
    validateInteger(connectionsCheckingInterval, 'connectionsCheckingInterval', 0);
    this.connectionsCheckingInterval = connectionsCheckingInterval;
  } else {
    this.connectionsCheckingInterval = 30_000; // 30 seconds
  }

  const requireHostHeader = options.requireHostHeader;
  if (requireHostHeader !== undefined) {
    validateBoolean(requireHostHeader, 'options.requireHostHeader');
    this.requireHostHeader = requireHostHeader;
  } else {
    this.requireHostHeader = true;
  }

  const joinDuplicateHeaders = options.joinDuplicateHeaders;
  if (joinDuplicateHeaders !== undefined) {
    validateBoolean(joinDuplicateHeaders, 'options.joinDuplicateHeaders');
  }
  this.joinDuplicateHeaders = joinDuplicateHeaders;

  const rejectNonStandardBodyWrites = options.rejectNonStandardBodyWrites;
  if (rejectNonStandardBodyWrites !== undefined) {
    validateBoolean(rejectNonStandardBodyWrites, 'options.rejectNonStandardBodyWrites');
    this.rejectNonStandardBodyWrites = rejectNonStandardBodyWrites;
  } else {
    this.rejectNonStandardBodyWrites = false;
  }

  const shouldUpgradeCallback = options.shouldUpgradeCallback;
  if (shouldUpgradeCallback !== undefined) {
    validateFunction(shouldUpgradeCallback, 'options.shouldUpgradeCallback');
    this.shouldUpgradeCallback = shouldUpgradeCallback;
  } else {
    this.shouldUpgradeCallback = function() {
      return this.listenerCount('upgrade') > 0;
    };
  }
}

function setupConnectionsTracking() {
  // Start connection handling
  this[kConnections] ||= new ConnectionsList();

  // Listening again cancels the timeout of a previous close().
  // An earlier 'listening' listener may have closed the server with a new timeout.
  if (this[kCloseTimeout] != null && this.listening) {
    clearCloseTimeout.call(this);
  }

  if (this[kConnectionsCheckingInterval]) {
    clearInterval(this[kConnectionsCheckingInterval]);
  }
  // This checker is started without checking whether any headersTimeout or requestTimeout is non zero
  // otherwise it would not be started if such timeouts are modified after createServer.
  this[kConnectionsCheckingInterval] =
    setInterval(checkConnections.bind(this), this.connectionsCheckingInterval).unref();
}

// A connection is closing if `close()` was called since it was accepted.
// A count rather than a flag, so a later `listen()` doesn't undo it.
function isClosing(state) {
  return state.closeCount !== state.server[kCloseCount];
}

// Whether `res` is the last response queued on its connection. While closing,
// only that one ends the connection, so accepted pipelined requests are still
// answered. A queued response has no socket yet, so look at the state instead.
function isLastResponse(res, state) {
  const last = state.outgoing?.last ?? state.socket._httpMessage;
  return last === res;
}

function httpServerPreClose(server) {
  server[kCloseCount]++;
  server.closeIdleConnections();
  clearInterval(server[kConnectionsCheckingInterval]);
}

function onCloseTimeout(server) {
  clearCloseTimeout.call(server);
  server.closeAllConnections();
}

// Attached as a 'close' listener only while kCloseTimeout is set.
function clearCloseTimeout() {
  clearTimeout(this[kCloseTimeout]);
  this[kCloseTimeout] = null;
  this.removeListener('close', clearCloseTimeout);
}

// Shared by http.Server and https.Server.
function httpServerClose(server, superClose, options, callback) {
  let timeout;
  if (typeof options === 'function') {
    callback = options;
  } else if (options !== null && typeof options === 'object') {
    // Other values are ignored for backward compatibility.
    timeout = options.timeout;
    if (timeout !== undefined) {
      validateInteger(timeout, 'options.timeout', 1, TIMEOUT_MAX);
    }
  }

  // A new listen can succeed and be closed again before emitting 'listening'.
  if (server[kCloseTimeout] != null && server.listening) {
    clearCloseTimeout.call(server);
  }
  httpServerPreClose(server);
  superClose.call(server, callback);

  if (timeout !== undefined) {
    // When close() is called more than once, the earliest deadline wins.
    const deadline = timersBinding.getLibuvNow() + timeout;
    if (server[kCloseTimeout] == null) {
      server.once('close', clearCloseTimeout);
    } else if (deadline >= server[kCloseDeadline]) {
      return;
    } else {
      clearTimeout(server[kCloseTimeout]);
    }
    server[kCloseDeadline] = deadline;
    // Open connections keep the event loop alive on their own.
    server[kCloseTimeout] =
      setTimeout(onCloseTimeout, timeout, server).unref();
  }
}

function Server(options, requestListener) {
  if (!(this instanceof Server)) {
    return deprecateInstantiation(Server, 'DEP0195', options, requestListener);
  }

  if (typeof options === 'function') {
    requestListener = options;
    options = kEmptyObject;
  } else if (options == null) {
    options = kEmptyObject;
  } else {
    validateObject(options, 'options');
  }

  storeHTTPOptions.call(this, options);

  net.Server.call(
    this,
    { allowHalfOpen: true, noDelay: options.noDelay ?? true,
      keepAlive: options.keepAlive,
      keepAliveInitialDelay: options.keepAliveInitialDelay,
      highWaterMark: options.highWaterMark });

  if (requestListener) {
    this.on('request', requestListener);
  }

  // Similar option to this. Too lazy to write my own docs.
  // http://www.squid-cache.org/Doc/config/half_closed_clients/
  // https://wiki.squid-cache.org/SquidFaq/InnerWorkings#What_is_a_half-closed_filedescriptor.3F
  this.httpAllowHalfOpen = false;

  this.on('connection', connectionListener);
  this.on('listening', setupConnectionsTracking);

  this.timeout = 0;
  this.maxHeadersCount = null;
  this.maxRequestsPerSocket = 0;

  this[kUniqueHeaders] = parseUniqueHeadersOption(options.uniqueHeaders);
}
ObjectSetPrototypeOf(Server.prototype, net.Server.prototype);
ObjectSetPrototypeOf(Server, net.Server);

Server.prototype.close = function close(options, callback) {
  httpServerClose(this, net.Server.prototype.close, options, callback);
  return this;
};

Server.prototype[SymbolAsyncDispose] = assignFunctionName(SymbolAsyncDispose, async function() {
  await promisify(this.close).call(this);
});

Server.prototype.closeAllConnections = function closeAllConnections() {
  if (!this[kConnections]) {
    return;
  }

  const connections = this[kConnections].all();

  for (let i = 0, l = connections.length; i < l; i++) {
    connections[i].socket.destroy();
  }
};

Server.prototype.closeIdleConnections = function closeIdleConnections() {
  if (!this[kConnections]) {
    return;
  }

  // Get connections which don't have an incomplete incoming request.
  const connections = this[kConnections].idle();

  for (let i = 0, l = connections.length; i < l; i++) {
    // Skip connections with incomplete outgoing responses.
    if (connections[i].socket._httpMessage &&
        !connections[i].socket._httpMessage.writableFinished) {
      continue;
    }

    connections[i].socket.destroy();
  }
};

Server.prototype.setTimeout = function setTimeout(msecs, callback) {
  this.timeout = msecs;
  if (callback)
    this.on('timeout', callback);
  return this;
};

Server.prototype[EE.captureRejectionSymbol] =
assignFunctionName(EE.captureRejectionSymbol, function(err, event, ...args) {
  switch (event) {
    case 'request': {
      const { 1: res } = args;
      if (!res.headersSent && !res.writableEnded) {
        // Don't leak headers.
        const names = res.getHeaderNames();
        for (let i = 0; i < names.length; i++) {
          res.removeHeader(names[i]);
        }
        res.statusCode = 500;
        res.end(STATUS_CODES[500]);
      } else {
        res.destroy();
      }
      break;
    }
    default:
      ReflectApply(
        net.Server.prototype[SymbolFor('nodejs.rejection')],
        this, arguments);
  }
});

function checkConnections() {
  const headersTimeout =
    NumberIsFinite(this.headersTimeout) && this.headersTimeout >= 0 ?
      this.headersTimeout : 0;
  const requestTimeout =
    NumberIsFinite(this.requestTimeout) && this.requestTimeout >= 0 ?
      this.requestTimeout : 0;

  if (headersTimeout === 0 && requestTimeout === 0) {
    return;
  }

  const expired = this[kConnections].expired(headersTimeout, requestTimeout);

  for (let i = 0; i < expired.length; i++) {
    const socket = expired[i].socket;

    if (socket) {
      onRequestTimeout(socket);
    }
  }
}

function connectionListener(socket) {
  defaultTriggerAsyncIdScope(
    getOrSetAsyncId(socket), connectionListenerInternal, this, socket,
  );
}

function connectionListenerInternal(server, socket) {
  debug('SERVER new http connection');

  // Ensure that the server property of the socket is correctly set.
  // See https://github.com/nodejs/node/issues/13435
  socket.server = server;

  // If the user has added a listener to the server,
  // request, or response, then it's their responsibility.
  // otherwise, destroy on timeout by default
  if (server.timeout && typeof socket.setTimeout === 'function')
    socket.setTimeout(server.timeout);
  socket.on('timeout', socketOnTimeout);

  // Sockets can be handed to a server that is not listening, for instance
  // via server.emit('connection', socket). Start tracking connections here
  // so that headersTimeout and requestTimeout still apply to them.
  if (!server[kConnections]) {
    setupConnectionsTracking.call(server);
  }

  const parser = parsers.alloc();

  const lenientFlags = calculateLenientFlags(server.httpValidation, server.insecureHTTPParser);

  // Propagate headers limit from server instance to parser
  if (typeof server.maxHeadersCount === 'number') {
    parser.maxHeaderPairs = server.maxHeadersCount << 1;
  }

  // TODO(addaleax): This doesn't play well with the
  // `async_hooks.currentResource()` proposal, see
  // https://github.com/nodejs/node/pull/21313
  parser.initialize(
    HTTPParser.REQUEST,
    new HTTPServerAsyncResource('HTTPINCOMINGMESSAGE', socket),
    server.maxHeaderSize || 0,
    lenientFlags,
    server[kConnections],
    parser.maxHeaderPairs,
  );
  parser.socket = socket;
  socket.parser = parser;

  const state = {
    onData: null,
    onEnd: null,
    onClose: null,
    onDrain: null,
    // Responses that wait for an earlier one to finish. This is a MessageQueue
    // once there are any, most connections never need it.
    outgoing: undefined,
    incoming: new MessageQueue(),
    // `outgoingData` is an approximate amount of bytes queued through all
    // inactive responses. If more data than the high watermark is queued - we
    // need to pause TCP socket/HTTP parser, and wait until the data will be
    // sent to the client.
    outgoingData: 0,
    requestsCount: 0,
    keepAliveTimeoutSet: false,
    onPendingData: null,
    server,
    socket,
    closeCount: server[kCloseCount],
  };
  state.onPendingData = updateOutgoingData.bind(undefined, socket, state);
  state.onData = socketOnData.bind(undefined,
                                   server, socket, parser, state);
  state.onEnd = socketOnEnd.bind(undefined,
                                 server, socket, parser, state);
  state.onClose = socketOnClose.bind(undefined,
                                     socket, state);
  state.onDrain = socketOnDrain.bind(undefined,
                                     socket, state);
  state.onMessageBegin = onParserMessageBegin.bind(
    undefined, server, socket, parser, state);
  socket.on('data', state.onData);
  socket.on('error', socketOnError);
  socket.on('end', state.onEnd);
  socket.on('close', state.onClose);
  socket.on('drain', state.onDrain);
  parser.onIncoming = parserOnIncoming.bind(undefined,
                                            server, socket, state);

  // We are consuming socket, so it won't get any actual data
  socket.on('resume', onSocketResume);
  socket.on('pause', onSocketPause);

  // Overrides to unconsume on `data`, `readable` listeners
  socket.on = generateSocketListenerWrapper('on');
  socket.addListener = generateSocketListenerWrapper('addListener');
  socket.prependListener = generateSocketListenerWrapper('prependListener');
  socket.setEncoding = socketSetEncoding;

  // We only consume the socket if it has never been consumed before.
  if (socket._handle?.isStreamBase &&
      !socket._handle._consumed) {
    parser._consumed = true;
    socket._handle._consumed = true;
    parser.consume(socket._handle);
  }
  parser[kOnExecute] =
    onParserExecute.bind(undefined,
                         server, socket, parser, state);

  parser[kOnTimeout] =
    onParserTimeout.bind(undefined,
                         server, socket);

  socket._paused = false;
}

function socketSetEncoding() {
  throw new ERR_HTTP_SOCKET_ENCODING();
}

function updateOutgoingData(socket, state, delta) {
  state.outgoingData += delta;
  socketOnDrain(socket, state);
}

// If we previously paused, then start reading again unless there still is too
// much data or too many requests queued.
function resumeIfPossible(socket, state) {
  if (socket._paused &&
      state.outgoingData <= socket.writableHighWaterMark &&
      state.incoming.length < kMaxPendingRequests) {
    socket._paused = false;
    if (socket.parser)
      socket.parser.resume();
    socket.resume();
  }
}

function socketOnDrain(socket, state) {
  resumeIfPossible(socket, state);

  const msg = socket._httpMessage;
  // Only emit 'drain' once the message has no data pending anywhere, so that
  // msg.writableLength === 0 when the event fires. socketOnDrain is called
  // synchronously from updateOutgoingData during _flushOutput, at which point
  // the bytes we just handed to the socket (or the stale outputSize) mean
  // the message is not actually drained yet - we wait for the socket's
  // own 'drain' event instead.
  if (msg && !msg.finished && msg[kNeedDrain] && msg.writableLength === 0) {
    msg[kNeedDrain] = false;
    msg.emit('drain');
  }
}

function socketOnTimeout() {
  const req = this.parser?.incoming;
  const reqTimeout = req && !req.complete && req.emit('timeout', this);
  const res = this._httpMessage;
  const resTimeout = res && res.emit('timeout', this);
  const serverTimeout = this.server.emit('timeout', this);

  if (!reqTimeout && !resTimeout && !serverTimeout)
    this.destroy();
}

function socketOnClose(socket, state) {
  debug('server socket close');
  freeParser(socket.parser, null, socket);
  abortIncoming(state.incoming);
  if (state.outgoing !== undefined)
    abortOutgoing(state.outgoing);
}

function abortIncoming(incoming) {
  while (incoming.length) {
    const req = incoming.shift();
    req.destroy(new ConnResetException('aborted'));
  }
}

function abortOutgoing(outgoing) {
  while (outgoing.length) {
    const req = outgoing.shift();
    req.destroy(new ConnResetException('aborted'));
  }
}

function socketOnEnd(server, socket, parser, state) {
  const ret = parser.finish();

  if (ret instanceof Error) {
    debug('parse error');
    // socketOnError has additional logic and will call socket.destroy(err).
    socketOnError.call(socket, ret);
  } else if (!server.httpAllowHalfOpen) {
    socket.end();
  } else if (state.outgoing?.length) {
    state.outgoing.last._last = true;
  } else if (socket._httpMessage) {
    socket._httpMessage._last = true;
  } else {
    socket.end();
  }
}

function socketOnData(server, socket, parser, state, d) {
  // The llhttp parser is not reentrant. JS that runs in a parser callback can
  // make the socket emit 'data' synchronously, for example by pushing into a
  // Duplex. Put the data back and parse it after the current call.
  if (parser[kParserExecuting]) {
    socket.pause();
    socket.unshift(d);
    parser[kParserDeferred] = true;
    return;
  }
  if (socket._paused) {
    // We stopped reading, but the user read from the socket nevertheless, for
    // example in a 'readable' listener. Putting the data back would only make
    // them read it again, so parse it. The parser is paused again afterwards.
    parser.resume();
  }
  debug('SERVER socketOnData %d', d.length);

  parser[kParserExecuting] = true;
  let ret;
  try {
    ret = parser.execute(d);
  } finally {
    parser[kParserExecuting] = false;
  }
  const deferred = parser[kParserDeferred];
  parser[kParserDeferred] = false;

  onParserExecuteCommon(server, socket, parser, state, ret, d);

  if (deferred && socket.parser === parser && !socket._paused &&
      !socket.destroyed) {
    socket.resume();
  }
}

function onRequestTimeout(socket) {
  // socketOnError has additional logic and will call socket.destroy(err).
  socketOnError.call(socket, new ERR_HTTP_REQUEST_TIMEOUT());
}

function onParserMessageBegin(server, socket, parser, state) {
  parser[kOnMessageBegin] = null;
  resetSocketTimeout(server, socket, state);
}

function onParserExecute(server, socket, parser, state, ret) {
  // When underlying `net.Socket` instance is consumed - no
  // `data` events are emitted, and thus `socket.setTimeout` fires the
  // callback even if the data is constantly flowing into the socket.
  // See, https://github.com/nodejs/node/commit/ec2822adaad76b126b5cccdeaa1addf2376c9aa6
  // Keep refreshing while a request body is still being received, even if its
  // response has already finished.
  if (!state.keepAliveTimeoutSet ||
      (parser.incoming !== null && !parser.incoming.complete)) {
    socket._unrefTimer();
  }
  debug('SERVER socketOnParserExecute %d', ret);
  onParserExecuteCommon(server, socket, parser, state, ret, undefined);
}

function onParserTimeout(server, socket) {
  const serverTimeout = server.emit('timeout', socket);

  if (!serverTimeout)
    socket.destroy();
}

const noop = () => {};
const badRequestResponse = Buffer.from(
  `HTTP/1.1 400 ${STATUS_CODES[400]}\r\n` +
  'Connection: close\r\n\r\n', 'ascii',
);
const requestTimeoutResponse = Buffer.from(
  `HTTP/1.1 408 ${STATUS_CODES[408]}\r\n` +
  'Connection: close\r\n\r\n', 'ascii',
);
const requestHeaderFieldsTooLargeResponse = Buffer.from(
  `HTTP/1.1 431 ${STATUS_CODES[431]}\r\n` +
  'Connection: close\r\n\r\n', 'ascii',
);

const requestChunkExtensionsTooLargeResponse = Buffer.from(
  `HTTP/1.1 413 ${STATUS_CODES[413]}\r\n` +
  'Connection: close\r\n\r\n', 'ascii',
);

function socketOnError(e) {
  // Ignore further errors
  this.removeListener('error', socketOnError);

  if (this.listenerCount('error', noop) === 0) {
    this.on('error', noop);
  }

  if (!this.server.emit('clientError', e, this)) {
    // Caution must be taken to avoid corrupting the remote peer.
    // Reply an error segment if there is no in-flight `ServerResponse`,
    // or no data of the in-flight one has been written yet to this socket.
    if (this.writable &&
        (!this._httpMessage || !this._httpMessage._headerSent)) {
      let response;

      switch (e.code) {
        case 'HPE_HEADER_OVERFLOW':
          response = requestHeaderFieldsTooLargeResponse;
          break;
        case 'HPE_CHUNK_EXTENSIONS_OVERFLOW':
          response = requestChunkExtensionsTooLargeResponse;
          break;
        case 'ERR_HTTP_REQUEST_TIMEOUT':
          response = requestTimeoutResponse;
          break;
        default:
          response = badRequestResponse;
          break;
      }

      this.write(response);
    }
    this.destroy(e);
  }
}

class UpgradeStream extends Duplex {
  constructor(socket, req) {
    super({
      allowHalfOpen: socket.allowHalfOpen,
    });

    this[kSocket] = socket;
    this[kIncomingMessage] = req;

    // Proxy error, end & closure events immediately.
    socket.on('error', (err) => this.destroy(err));

    socket.on('close', () => this.destroy());
    this.on('close', () => socket.destroy());

    socket.on('end', () => {
      this.push(null);

      // Match the socket behaviour, where 'end' will fire despite no 'data'
      // listeners if a socket with no pending data ends:
      if (this.readableLength === 0) {
        this.resume();
      }
    });

    // Other events (most notably, reading) all only
    // activate after requestBodyCompleted is called.
  }

  requestBodyCompleted(upgradeHead) {
    this[kIncomingMessage] = null;

    // When the request body is completed, we begin streaming all the
    // post-body data for the upgraded protocol:
    if (upgradeHead?.length > 0) {
      if (!this.push(upgradeHead)) {
        this[kSocket].pause();
      }
    }

    this[kSocket].on('data', (data) => {
      if (!this.push(data)) {
        this[kSocket].pause();
      }
    });
  }

  _read(size) {
    // Reading the upgrade stream starts the request stream flowing. It's
    // important that this happens, even if there are no listeners, or it
    // would be impossible to read this without explicitly reading all the
    // request body first, which is backward incompatible & awkward.
    this[kIncomingMessage]?.resume();

    // If we stopped reading, then the socket is resumed once enough of the
    // pending responses are written.
    if (!this[kSocket]._paused)
      this[kSocket].resume();
  }

  _final(callback) {
    this[kSocket].end(callback);
  }

  _write(chunk, encoding, callback) {
    this[kSocket].write(chunk, encoding, callback);
  }

  _destroy(err, callback) {
    this[kSocket].destroy(err);
    callback(err);
  }
}

function onParserExecuteCommon(server, socket, parser, state, ret, d) {
  if (socket.destroyed) {
    debug('ignoring parser result on destroyed socket');
    return;
  }

  socket[kTimeoutRefreshDisabled] = state.keepAliveTimeoutSet &&
    (parser.incoming === null || parser.incoming.complete);

  if (ret instanceof Error) {
    prepareError(ret, parser, d);
    debug('parse error', ret);
    socketOnError.call(socket, ret);
  } else if (parser.incoming?.upgrade) {
    // Upgrade or CONNECT
    const req = parser.incoming;
    debug('SERVER upgrade or connect', req.method);
    const eventName = req.method === 'CONNECT' ? 'connect' : 'upgrade';

    let upgradeStream;
    if (req.complete) {
      d ||= parser.getCurrentBuffer();

      socket.removeListener('data', state.onData);
      socket.removeListener('end', state.onEnd);
      socket.removeListener('close', state.onClose);
      socket.removeListener('drain', state.onDrain);
      socket.removeListener('error', socketOnError);
      socket.removeListener('timeout', socketOnTimeout);

      unconsume(parser, socket);
      socket.removeListener('resume', keepSocketPaused);
      parser.finish();
      freeParser(parser, req, socket);
      parser = null;
      if (socket._paused) {
        // We stopped reading because of pending responses, but whoever handles
        // the upgrade controls the socket from now on. Do not resume it when
        // those are written, and make the handle read again, like it does if
        // the socket is not paused.
        socket._paused = false;
        onSocketResume.call(socket);
      }

      // If the request is complete (no body, or all body read upfront) then
      // we just emit the socket directly as the upgrade stream.
      upgradeStream = socket;
    } else {
      // If the body hasn't been fully parsed yet, we emit immediately but
      // we add a wrapper around the socket to not expose incoming data
      // until the request body has finished.

      if (socket[kUpgradeStream]) {
        // We've already emitted the incomplete upgrade - nothing do to
        // until actual body parsing completion.
        return;
      }

      d ||= Buffer.alloc(0);

      upgradeStream = new UpgradeStream(socket, req);
      socket[kUpgradeStream] = upgradeStream;
    }

    if (server.listenerCount(eventName) > 0) {
      debug('SERVER have listener for %s', eventName);

      const bodyHead = d.slice(ret, d.length);

      if (req.complete && socket[kUpgradeStream]) {
        // Previously emitted, now completed - just activate the stream
        socket[kUpgradeStream].requestBodyCompleted(bodyHead);
      } else {
        socket.readableFlowing = null;
        server.emit(eventName, req, upgradeStream, bodyHead);
      }
    } else {
      // Got upgrade or CONNECT method, but have no handler.
      socket.destroy();
    }
  } else if (parser.incoming && parser.incoming.method === 'PRI') {
    debug('SERVER got PRI request');
    socket.destroy();
  }

  if (socket._paused && socket.parser) {
    // onIncoming paused the socket, we should pause the parser as well
    debug('pause parser');
    socket.parser.pause();
  }
}

function clearIncoming(req) {
  req ||= this;
  const parser = req.socket?.parser;
  // Reset the .incoming property so that the request object can be gc'ed.
  if (parser && parser.incoming === req) {
    if (req.readableEnded) {
      parser.incoming = null;
    } else {
      req.on('end', clearIncoming);
    }
  }
}

function resOnFinish(req, res, socket, state, server) {
  if (onResponseFinishChannel.hasSubscribers) {
    onResponseFinishChannel.publish({
      request: req,
      response: res,
      socket,
      server,
    });
  }

  // Usually the first incoming element should be our request.  it may
  // be that in the case abortIncoming() was called that the incoming
  // array will be empty.
  assert(state.incoming.length === 0 || state.incoming.first === req);

  req[kDetachAbortSignal]();
  state.incoming.shift();

  // If the user never called req.read(), and didn't pipe() or
  // .resume() or .on('data'), then we call req._dump() so that the
  // bytes will be pulled off the wire.
  if (!req._consuming && !req._readableState.resumeScheduled)
    req._dump();

  res.detachSocket(socket);
  clearIncoming(req);
  process.nextTick(emitCloseNT, res);

  // While closing, the last response ends it, even if it advertised keep-alive.
  if (res._last || (isClosing(state) && !state.outgoing?.length)) {
    if (typeof socket.destroySoon === 'function') {
      socket.destroySoon();
    } else {
      socket.end();
    }
  } else if (!state.outgoing?.length) {
    const keepAliveTimeout = NumberIsFinite(server.keepAliveTimeout) && server.keepAliveTimeout >= 0 ?
      server.keepAliveTimeout : 0;
    const keepAliveTimeoutBuffer = NumberIsFinite(server.keepAliveTimeoutBuffer) && server.keepAliveTimeoutBuffer >= 0 ?
      server.keepAliveTimeoutBuffer : 1e3;

    if (keepAliveTimeout && typeof socket.setTimeout === 'function') {
      // Extend the internal timeout by the configured buffer to reduce
      // the likelihood of ECONNRESET errors.
      // This allows fine-tuning beyond the advertised keepAliveTimeout.
      socket.setTimeout(keepAliveTimeout + keepAliveTimeoutBuffer);
      state.keepAliveTimeoutSet = true;
      // Only a new message may refresh an idle keep-alive timeout.
      socket[kTimeoutRefreshDisabled] =
        socket.parser?.incoming?.complete !== false;
      if (socket.parser) {
        socket.parser[kOnMessageBegin] = state.onMessageBegin;
      }
    }
  } else {
    // Start sending the next message
    const m = state.outgoing.shift();
    if (m) {
      m.assignSocket(socket);
    }
    // There is one pending request less now. If the socket has to drain first,
    // then socketOnDrain() is going to resume reading.
    if (socket._paused && !socket._writableState.needDrain) {
      resumeIfPossible(socket, state);
    }
  }
}

function emitCloseNT(self) {
  if (!self._closed) {
    self.destroyed = true;
    self._closed = true;
    self.emit('close');
  }
}

const kHostMissing = 0;
const kHostValid = 1;
const kHostInvalid = 2;

// RFC 9112 section 3.2: a server MUST respond with a 400 to a request with a
// Host header field with an invalid value. Scans rawHeaders instead of
// materializing the req.headers object; only the first req[kHeadersCount]
// entries are considered, matching what the req.headers getter exposes.
function checkHostHeader(req) {
  const rawHeaders = req.rawHeaders;
  const count = req[kHeadersCount];
  let found = false;
  for (let i = 0; i < count; i += 2) {
    const key = rawHeaders[i];
    if (key.length === 4 && asciiEqualIgnoreCase(key, 'host')) {
      // Every value is validated, but a repeated Host header keeps the
      // first value downstream, as req.headers does.
      if (!isValidHostValue(rawHeaders[i + 1])) return kHostInvalid;
      found = true;
    }
  }
  return found ? kHostValid : kHostMissing;
}

function isHexDigit(c) {
  return (c >= 48 && c <= 57) || (c >= 97 && c <= 102) || (c >= 65 && c <= 70);
}

// unreserved / sub-delims from RFC 3986 sections 2.2 and 2.3.
function isRegNameChar(c) {
  if ((c >= 48 && c <= 57) || (c >= 65 && c <= 90) || (c >= 97 && c <= 122))
    return true;
  switch (c) {
    case 33: case 36: case 38: case 39: case 40: case 41: case 42: case 43:
    case 44: case 45: case 46: case 59: case 61: case 95: case 126:
      return true;
    default:
      return false;
  }
}

// IP-literal = "[" ( IPv6address / IPvFuture ) "]", without the brackets.
function isValidIpLiteral(literal) {
  const len = literal.length;
  if (len === 0) return false;
  // A zone id (RFC 6874) is not part of the RFC 3986 grammar.
  if (literal.indexOf('%') !== -1) return false;
  const first = literal.charCodeAt(0);
  if (first === 118 /* v */ || first === 86 /* V */) {
    // IPvFuture = "v" 1*HEXDIG "." 1*( unreserved / sub-delims / ":" )
    let i = 1;
    for (; i < len && isHexDigit(literal.charCodeAt(i)); i++);
    if (i === 1 || i + 1 >= len || literal.charCodeAt(i) !== 46 /* . */)
      return false;
    for (i++; i < len; i++) {
      const c = literal.charCodeAt(i);
      if (!isRegNameChar(c) && c !== 58 /* : */) return false;
    }
    return true;
  }
  return isIPv6(literal);
}

// RFC 3986 section 3.2: Host = uri-host [ ":" port ], where uri-host is an
// IP-literal, an IPv4address or a reg-name. An empty host is a valid empty
// reg-name, as RFC 9112 section 3.2 requires for an authority-less target.
function isValidHostValue(value) {
  const len = value.length;
  let i = 0;
  if (len > 0 && value.charCodeAt(0) === 91 /* [ */) {
    let j = 1;
    for (; j < len; j++) {
      if (value.charCodeAt(j) === 93 /* ] */) break;
    }
    if (j === len || !isValidIpLiteral(value.slice(1, j))) return false;
    i = j + 1;
  } else {
    for (; i < len; i++) {
      const c = value.charCodeAt(i);
      if (c === 58 /* : */) break;
      if (c === 37 /* % */) {
        // pct-encoded
        if (i + 2 >= len || !isHexDigit(value.charCodeAt(i + 1)) ||
            !isHexDigit(value.charCodeAt(i + 2))) {
          return false;
        }
        i += 2;
      } else if (!isRegNameChar(c)) {
        return false;
      }
    }
    // An empty host is only valid on its own, not followed by a port.
    if (i === 0 && i < len) return false;
  }
  // port = *DIGIT
  if (i < len) {
    if (value.charCodeAt(i) !== 58 /* : */) return false;
    for (i++; i < len; i++) {
      const c = value.charCodeAt(i);
      if (c < 48 || c > 57) return false;
    }
  }
  return true;
}

function hasBodyHeaders(req) {
  const rawHeaders = req.rawHeaders;
  const count = req[kHeadersCount];
  for (let i = 0; i < count; i += 2) {
    const key = rawHeaders[i];
    const length = key.length;
    if (length === 14) {
      if (asciiEqualIgnoreCase(key, 'content-length'))
        return true;
    } else if (length === 17) {
      if (asciiEqualIgnoreCase(key, 'transfer-encoding'))
        return true;
    }
  }
  return false;
}

// The options object passed to the ServerResponse constructor is identical
// for every request of a given server: cache it. Custom response classes get
// a fresh object since they may retain or mutate it.
function getResponseOptions(server, socket) {
  const highWaterMark = socket.writableHighWaterMark;
  const rejectNonStandardBodyWrites = server.rejectNonStandardBodyWrites;
  if (server[kServerResponse] !== ServerResponse) {
    return { highWaterMark, rejectNonStandardBodyWrites };
  }
  let options = server[kResponseOptions];
  if (options === undefined ||
      options.highWaterMark !== highWaterMark ||
      options.rejectNonStandardBodyWrites !== rejectNonStandardBodyWrites) {
    options = server[kResponseOptions] =
      { highWaterMark, rejectNonStandardBodyWrites };
  }
  return options;
}

// Shared 'finish' listener: everything resOnFinish needs is reachable from
// the response, avoiding a bound function per request.
function onResponseFinish() {
  const state = this[kConnectionState];
  resOnFinish(this.req, this, state.socket, state, state.server);
}

// The following callback is issued after the headers have been read on a
// new message. In this callback we setup the response object and pass it
// to the user.
function parserOnIncoming(server, socket, state, req, keepAlive) {
  if (socket.destroyed) {
    // Stop parsing the current buffer without dispatching the request.
    req.upgrade = false;
    return HPE_PAUSED;
  }

  resetSocketTimeout(server, socket, state);

  // A socket that has ended cannot send another response. While the server is
  // closing, the response in flight is also the last one on this connection
  // (RFC 9112 Section 9.6).
  if (socket.writableEnded || (isClosing(state) && socket._httpMessage)) {
    debug('dropping a request pipelined behind the last response');
    // That includes Upgrade and CONNECT requests. The parser does not parse
    // what follows one, clearing the flag keeps it from being emitted too.
    req.upgrade = false;
    req._dump();
    return 0;
  }

  if (req.upgrade) {
    req.upgrade = req.method === 'CONNECT' ||
                  !!server.shouldUpgradeCallback(req);
    if (req.upgrade) {
      return 0;
    }
    // The request is served as an ordinary one and the connection stays on
    // HTTP/1.1, so the parser has to keep reading it as HTTP as well.
    socket.parser.ignoreUpgrade();
  }

  state.incoming.push(req);

  // If the writable end isn't consuming, or if there are too many requests
  // without a response, then stop reading so that we don't become overwhelmed
  // by a flood of pipelined requests that may never be resolved.
  if (!socket._paused) {
    const ws = socket._writableState;
    if (ws.needDrain || state.outgoingData >= socket.writableHighWaterMark ||
        state.incoming.length >= kMaxPendingRequests) {
      socket._paused = true;
      // We also need to pause the parser, but don't do that until after
      // the call to execute, because we may still be processing the last
      // chunk.
      socket.pause();
    }
  }

  const res = new server[kServerResponse](req, getResponseOptions(server, socket));
  res._keepAliveTimeout = server.keepAliveTimeout;
  res._maxRequestsPerSocket = server.maxRequestsPerSocket;
  res._onPendingData = state.onPendingData;
  res[kConnectionState] = state;

  res.shouldKeepAlive = keepAlive;
  res[kUniqueHeaders] = server[kUniqueHeaders];

  if (onRequestStartChannel.hasSubscribers) {
    onRequestStartChannel.publish({
      request: req,
      response: res,
      socket,
      server,
    });
  }

  // Check if we should optimize empty requests (those without Content-Length or Transfer-Encoding headers)
  const shouldOptimize = server[kOptimizeEmptyRequests] === true && !hasBodyHeaders(req);

  if (shouldOptimize) {
    // Fast processing where emitting 'data', 'end' and 'close' events is
    // skipped and data is dumped.
    // This avoids a lot of unnecessary overhead otherwise introduced by
    // stream.Readable life cycle rules. The downside is that this will
    // break some servers that read bodies for methods that don't have body headers.
    req._dumpAndCloseReadable();
    req._read();
  }

  if (socket._httpMessage) {
    // There are already pending outgoing res, append.
    state.outgoing ??= new MessageQueue();
    state.outgoing.push(res);
  } else {
    res.assignSocket(socket);
  }

  // When we're finished writing the response, check if this is the last
  // response, if so destroy the socket.
  res.on('finish', onResponseFinish);

  let handled = false;

  if (server.requireHostHeader) {
    // RFC 9112 section 3.2: a 400 is required for a Host header field with
    // an invalid value, and for an HTTP/1.1 request that lacks a Host header
    // field.
    const host = checkHostHeader(req);
    // The lenient header parser accepts invalid HTTP, so invalid Host values
    // are allowed with it, as with other header validation. The relaxed
    // header value mode only relaxes header values, not this check.
    const lenient = host === kHostInvalid &&
      (calculateLenientFlags(server.httpValidation,
                             server.insecureHTTPParser) &
       HTTPParser.kLenientHeaders) !== 0;
    if ((host === kHostInvalid && !lenient) ||
        (host === kHostMissing &&
         req.httpVersionMajor === 1 && req.httpVersionMinor === 1)) {
      res.writeHead(400, ['Connection', 'close']);
      res.end();
      return 0;
    }
  }

  if (req.httpVersionMajor === 1 && req.httpVersionMinor === 1) {

    const isRequestsLimitSet = (
      typeof server.maxRequestsPerSocket === 'number' &&
      server.maxRequestsPerSocket > 0
    );

    if (isRequestsLimitSet) {
      state.requestsCount++;
      res.maxRequestsOnConnectionReached = (
        server.maxRequestsPerSocket <= state.requestsCount);
    }

    if (isRequestsLimitSet &&
      (server.maxRequestsPerSocket < state.requestsCount)) {
      handled = true;
      server.emit('dropRequest', req, socket);
      res.writeHead(503);
      res.end();
    } else {
      const expect = getRawHeader(req, 'expect', true);
      if (expect !== undefined) {
        handled = true;

        if (continueExpression.test(expect)) {
          res._expect_continue = true;
          if (server.listenerCount('checkContinue') > 0) {
            server.emit('checkContinue', req, res);
          } else {
            res.writeContinue();
            server.emit('request', req, res);
          }
        } else if (server.listenerCount('checkExpectation') > 0) {
          server.emit('checkExpectation', req, res);
        } else {
          res.writeHead(417);
          res.end();
        }
      }
    }
  }

  if (!handled) {
    server.emit('request', req, res);
  }

  if (socket.destroyed) {
    return HPE_PAUSED;
  }

  return 0;  // No special treatment.
}

function resetSocketTimeout(server, socket, state) {
  if (!state.keepAliveTimeoutSet)
    return;

  if (socket.parser) {
    socket.parser[kOnMessageBegin] = null;
  }
  socket[kTimeoutRefreshDisabled] = false;
  socket.setTimeout(server.timeout || 0);
  state.keepAliveTimeoutSet = false;
}

function onSocketResume() {
  // It may seem that the socket is resumed, but this is an enemy's trick to
  // deceive us! `resume` is emitted asynchronously, and may be called from
  // `incoming.readStart()`. Stop the socket again here, just to preserve the
  // state.
  //
  // We don't care about stream semantics for the consumed socket anyway.
  if (this._paused) {
    this.pause();
    return;
  }

  if (this._handle && !this._handle.reading) {
    this._handle.reading = true;
    this._handle.readStart();
  }
}

// Replaces onSocketResume() when the socket is not consumed anymore. Reading is
// up to the stream then, but the user or an UpgradeStream can still resume the
// socket while we need it to be paused.
function keepSocketPaused() {
  if (this._paused)
    this.pause();
}

function onSocketPause() {
  if (this._handle?.reading) {
    this._handle.reading = false;
    this._handle.readStop();
  }
}

function unconsume(parser, socket) {
  if (socket._handle) {
    if (parser._consumed)
      parser.unconsume();
    parser._consumed = false;
    socket.removeListener('pause', onSocketPause);
    socket.removeListener('resume', onSocketResume);
    // This is called for every 'data' and 'readable' listener.
    socket.removeListener('resume', keepSocketPaused);
    socket.on('resume', keepSocketPaused);
  }
}

function generateSocketListenerWrapper(originalFnName) {
  return function socketListenerWrap(ev, fn) {
    const res = net.Socket.prototype[originalFnName].call(this,
                                                          ev, fn);
    if (!this.parser) {
      this.on = net.Socket.prototype.on;
      this.addListener = net.Socket.prototype.addListener;
      this.prependListener = net.Socket.prototype.prependListener;
      return res;
    }

    if (ev === 'data' || ev === 'readable')
      unconsume(this.parser, this);

    return res;
  };
}

module.exports = {
  STATUS_CODES,
  Server,
  ServerResponse,
  setupConnectionsTracking,
  storeHTTPOptions,
  _connectionListener: connectionListener,
  kServerResponse,
  httpServerClose,
  httpServerPreClose,
  kConnectionsCheckingInterval,
};
