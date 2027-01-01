'use strict';

const {
  ArrayIsArray,
  Boolean,
  ObjectAssign,
  ObjectHasOwn,
  ObjectKeys,
  ObjectSetPrototypeOf,
  Proxy,
  ReflectGetPrototypeOf,
  Symbol,
} = primordials;

const {
  AbortController,
  getControllerSignal,
  signalAbort,
} = require('internal/abort_controller');

const assert = require('internal/assert');
const Stream = require('stream');
const { Readable } = Stream;
const {
  constants: {
    HTTP2_HEADER_AUTHORITY,
    HTTP2_HEADER_CONNECTION,
    HTTP2_HEADER_METHOD,
    HTTP2_HEADER_PATH,
    HTTP2_HEADER_SCHEME,
    HTTP2_HEADER_STATUS,

    HTTP_STATUS_CONTINUE,
    HTTP_STATUS_EARLY_HINTS,
    HTTP_STATUS_EXPECTATION_FAILED,
    HTTP_STATUS_METHOD_NOT_ALLOWED,
    HTTP_STATUS_OK,
    HTTP_STATUS_PROCESSING,
  },
} = internalBinding('http2');
const {
  codes: {
    ERR_HTTP2_HEADERS_SENT,
    ERR_HTTP2_INFO_STATUS_NOT_ALLOWED,
    ERR_HTTP2_INVALID_HEADER_VALUE,
    ERR_HTTP2_INVALID_STREAM,
    ERR_HTTP2_NO_SOCKET_MANIPULATION,
    ERR_HTTP2_PSEUDOHEADER_NOT_ALLOWED,
    ERR_HTTP2_STATUS_INVALID,
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
    ERR_INVALID_HTTP_TOKEN,
    ERR_STREAM_WRITE_AFTER_END,
  },
  hideStackFrames,
} = require('internal/errors');
const {
  validateFunction,
  validateString,
  validateLinkHeaderValue,
  validateObject,
} = require('internal/validators');
const {
  kAutoEmptyTrailers,
  kDisableAutoTrailers,
  kSocket,
  kRequest,
  kProxySocket,
  kConsumeInbound,
  kIncomplete,
  kLocalClose,
  assertValidPseudoHeader,
  getAuthority,
} = require('internal/http2/util');

const { _checkIsHttpToken: checkIsHttpToken } = require('internal/http/common');

const kBeginSend = Symbol('begin-send');
const kState = Symbol('state');
const kStream = Symbol('stream');
const kResponse = Symbol('response');
const kHeaders = Symbol('headers');
const kRawHeaders = Symbol('rawHeaders');
const kTrailers = Symbol('trailers');
const kRawTrailers = Symbol('rawTrailers');
const kSetHeader = Symbol('setHeader');
const kAppendHeader = Symbol('appendHeader');
const kAborted = Symbol('aborted');
const kAbortController = Symbol('kAbortController');

let statusMessageWarned = false;
let statusConnectionHeaderWarned = false;

// Defines and implements an API compatibility layer on top of the core
// HTTP/2 implementation, intended to provide an interface that is as
// close as possible to the current require('http') API

const assertValidHeader = hideStackFrames((name, value) => {
  if (name === '' ||
      typeof name !== 'string' ||
      name.includes(' ')) {
    throw new ERR_INVALID_HTTP_TOKEN.HideStackFramesError('Header name', name);
  }
  if (isPseudoHeader(name)) {
    throw new ERR_HTTP2_PSEUDOHEADER_NOT_ALLOWED.HideStackFramesError();
  }
  if (value === undefined || value === null) {
    throw new ERR_HTTP2_INVALID_HEADER_VALUE.HideStackFramesError(value, name);
  }
  if (!isConnectionHeaderAllowed(name, value)) {
    connectionHeaderMessageWarn();
  }
});

function isPseudoHeader(name) {
  switch (name) {
    case HTTP2_HEADER_STATUS:    // :status
    case HTTP2_HEADER_METHOD:    // :method
    case HTTP2_HEADER_PATH:      // :path
    case HTTP2_HEADER_AUTHORITY: // :authority
    case HTTP2_HEADER_SCHEME:    // :scheme
      return true;
    default:
      return false;
  }
}

function statusMessageWarn() {
  if (statusMessageWarned === false) {
    process.emitWarning(
      'Status message is not supported by HTTP/2 (RFC7540 8.1.2.4)',
      'UnsupportedWarning',
    );
    statusMessageWarned = true;
  }
}

function isConnectionHeaderAllowed(name, value) {
  return name !== HTTP2_HEADER_CONNECTION ||
         value === 'trailers';
}

function connectionHeaderMessageWarn() {
  if (statusConnectionHeaderWarned === false) {
    process.emitWarning(
      'The provided connection header is not valid, ' +
      'the value will be dropped from the header and ' +
      'will never be in use.',
      'UnsupportedWarning',
    );
    statusConnectionHeaderWarned = true;
  }
}

function onStreamData(chunk) {
  const request = this[kRequest];
  if (request === undefined) return;
  const canContinue = request.push(chunk);
  if (!canContinue) this.pause();
}

function onStreamTrailers(trailers, flags, rawTrailers) {
  const request = this[kRequest];
  if (request !== undefined) {
    ObjectAssign(request[kTrailers], trailers);
    request[kRawTrailers].push(...rawTrailers);
  }
}

function onStreamEnd() {
  // Cause the request stream to end as well. Skip when the body is
  // incomplete (the peer never sent END_STREAM and the stream was torn down,
  // e.g. reset, local close, or session teardown); destroying the readable on
  // close emits 'end' spuriously, so it must not reach the compat request.
  const request = this[kRequest];
  if (request !== undefined && !this[kIncomplete])
    this[kRequest].push(null);
}

function onStreamError(error) {
  // Mirror HTTP/1's IncomingMessage._destroy: forward 'error' to req
  // only when a listener is attached. Pushed streams have no request.
  const request = this[kRequest];
  if (request != null && request.listenerCount('error') > 0)
    request.emit('error', error);
}

function onRequestPause() {
  this[kStream].pause();
}

function onRequestResume() {
  this[kStream].resume();
}

function onStreamDrain() {
  const response = this[kResponse];
  if (response !== undefined)
    response.emit('drain');
}

function onStreamAbortedRequest() {
  const request = this[kRequest];
  if (request !== undefined && request[kState].closed === false) {
    request[kAborted] = true;
    // Abort before emitting so that 'aborted' listeners observe an aborted
    // signal whether or not it was accessed before.
    abortRequestSignal(request);
    request.emit('aborted');
  }
}

// Like HTTP/1, where the signal is detached once the response finishes, a
// stream that closes after the whole response was sent completed normally.
// The response is complete once the frame that ends the stream was sent.
function isResponseComplete(stream) {
  return stream[kLocalClose];
}

function abortRequestSignal(request) {
  const ac = request[kAbortController];
  if (ac !== null)
    signalAbort(ac);
}

function onStreamAbortedResponse() {
  // non-op for now
}

function resumeStream(stream) {
  stream.resume();
}

const proxySocketHandler = {
  has(stream, prop) {
    const ref = stream.session !== undefined ? stream.session[kSocket] : stream;
    return (prop in stream) || (prop in ref);
  },

  get(stream, prop) {
    switch (prop) {
      case 'on':
      case 'once':
      case 'end':
      case 'emit':
      case 'destroy':
        return stream[prop].bind(stream);
      case 'writable':
      case 'destroyed':
        return stream[prop];
      case 'readable': {
        if (stream.destroyed)
          return false;
        const request = stream[kRequest];
        return request ? request.readable : stream.readable;
      }
      case 'setTimeout': {
        const session = stream.session;
        if (session !== undefined)
          return session.setTimeout.bind(session);
        return stream.setTimeout.bind(stream);
      }
      case 'write':
      case 'read':
      case 'pause':
      case 'resume':
        throw new ERR_HTTP2_NO_SOCKET_MANIPULATION();
      default: {
        const ref = stream.session !== undefined ?
          stream.session[kSocket] : stream;
        const value = ref[prop];
        return typeof value === 'function' ?
          value.bind(ref) :
          value;
      }
    }
  },
  getPrototypeOf(stream) {
    if (stream.session !== undefined)
      return ReflectGetPrototypeOf(stream.session[kSocket]);
    return ReflectGetPrototypeOf(stream);
  },
  set(stream, prop, value) {
    switch (prop) {
      case 'writable':
      case 'readable':
      case 'destroyed':
      case 'on':
      case 'once':
      case 'end':
      case 'emit':
      case 'destroy':
        stream[prop] = value;
        return true;
      case 'setTimeout': {
        const session = stream.session;
        if (session !== undefined)
          session.setTimeout = value;
        else
          stream.setTimeout = value;
        return true;
      }
      case 'write':
      case 'read':
      case 'pause':
      case 'resume':
        throw new ERR_HTTP2_NO_SOCKET_MANIPULATION();
      default: {
        const ref = stream.session !== undefined ?
          stream.session[kSocket] : stream;
        ref[prop] = value;
        return true;
      }
    }
  },
};

function onStreamCloseRequest() {
  const req = this[kRequest];

  if (req === undefined)
    return;

  const state = req[kState];
  state.closed = true;

  this[kProxySocket] = null;
  this[kRequest] = undefined;

  if (!isResponseComplete(this))
    abortRequestSignal(req);

  // The peer closed the stream before END_STREAM, so the request body is
  // incomplete. Like http1's IncomingMessage on abort, destroy the request
  // instead of ending it, so 'end' is not emitted for a truncated body.
  // destroy() emits 'close'. If the request was already destroyed, it has
  // emitted 'close' or is about to, so do not emit it a second time.
  if (this[kIncomplete] || req.destroyed) {
    req.destroy();
    return;
  }

  req.push(null);
  // If the user didn't interact with incoming data and didn't pipe it,
  // dump it for compatibility with http1
  if (!state.didRead && !req._readableState.resumeScheduled)
    req.resume();

  req.emit('close');
}

// Shared between all Http2ServerRequest instances created without explicit
// options; the Readable constructor only reads from it.
const kDefaultRequestOptions = { autoDestroy: false };

function onStreamTimeout() {
  const req = this[kRequest];
  const res = this[kResponse];
  // Matches the HTTP/1 semantics in `socketOnTimeout`: re-emit the 'timeout'
  // event on the request and response objects, and only keep the stream open
  // if one of them had a listener to handle it. Otherwise the stream is
  // destroyed so that no response can be sent after the timeout.
  const reqTimeout = req && req.emit('timeout');
  const resTimeout = res && res.emit('timeout');
  if (!reqTimeout && !resTimeout)
    this.destroy();
}

function onRequestClose() {
  this[kStream][kConsumeInbound]();
}

class Http2ServerRequest extends Readable {
  constructor(stream, headers, options, rawHeaders) {
    super(options === undefined ?
      kDefaultRequestOptions :
      { autoDestroy: false, ...options });
    this[kState] = {
      closed: false,
      didRead: false,
    };
    // Headers in HTTP/1 are not initialized using Object.create(null) which,
    // although preferable, would simply break too much code. Ergo header
    // initialization using Object.create(null) in HTTP/2 is intentional.
    this[kHeaders] = headers;
    this[kRawHeaders] = rawHeaders;
    this[kTrailers] = { __proto__: null };
    this[kRawTrailers] = [];
    this[kStream] = stream;
    this[kAborted] = false;
    this[kAbortController] = null;
    stream[kProxySocket] = null;
    stream[kRequest] = this;

    // Pause the stream..
    stream.on('trailers', onStreamTrailers);
    stream.on('end', onStreamEnd);
    stream.on('error', onStreamError);
    stream.on('aborted', onStreamAbortedRequest);
    stream.on('close', onStreamCloseRequest);
    this.on('pause', onRequestPause);
    this.on('resume', onRequestResume);
    this.on('close', onRequestClose);
  }

  get aborted() {
    return this[kAborted];
  }

  get signal() {
    let ac = this[kAbortController];
    if (ac === null) {
      ac = this[kAbortController] = new AbortController();
      if (this[kAborted] ||
          (this[kState].closed && !isResponseComplete(this[kStream]))) {
        signalAbort(ac);
      }
    }
    return getControllerSignal(ac);
  }

  get complete() {
    return this[kAborted] ||
           this.readableEnded ||
           this[kState].closed ||
           this[kStream].destroyed;
  }

  get stream() {
    return this[kStream];
  }

  get headers() {
    return this[kHeaders];
  }

  get rawHeaders() {
    return this[kRawHeaders];
  }

  get trailers() {
    return this[kTrailers];
  }

  get rawTrailers() {
    return this[kRawTrailers];
  }

  get httpVersionMajor() {
    return 2;
  }

  get httpVersionMinor() {
    return 0;
  }

  get httpVersion() {
    return '2.0';
  }

  get socket() {
    const stream = this[kStream];
    const proxySocket = stream[kProxySocket];
    if (proxySocket === null)
      return stream[kProxySocket] = new Proxy(stream, proxySocketHandler);
    return proxySocket;
  }

  get connection() {
    return this.socket;
  }

  _read(nread) {
    const state = this[kState];
    assert(!state.closed);
    if (!state.didRead) {
      state.didRead = true;
      this[kStream].on('data', onStreamData);
    } else {
      process.nextTick(resumeStream, this[kStream]);
    }
  }

  _destroy(err, cb) {
    const stream = this[kStream];
    // Like http1's IncomingMessage, which destroys the socket, destroy the
    // underlying stream if the request is destroyed before it was read to
    // the end. Leave the stream alone after 'end', so that for example
    // `for await (const chunk of req)` does not abort the response.
    if (!this.readableEnded && !stream.destroyed) {
      // onStreamError forwards the error to the request.
      stream.destroy(err);
      cb();
      return;
    }
    // Mirror HTTP/1's IncomingMessage._destroy: emit 'error' only when a
    // listener is attached.
    cb(err != null && this.listenerCount('error') > 0 ? err : null);
  }

  read(n) {
    const chunk = super.read(n);
    if (chunk !== null)
      this[kStream][kConsumeInbound]();
    return chunk;
  }

  get method() {
    return this[kHeaders][HTTP2_HEADER_METHOD];
  }

  set method(method) {
    validateString(method, 'method');
    if (method.trim() === '')
      throw new ERR_INVALID_ARG_VALUE('method', method);

    this[kHeaders][HTTP2_HEADER_METHOD] = method;
  }

  get authority() {
    return getAuthority(this[kHeaders]);
  }

  get scheme() {
    return this[kHeaders][HTTP2_HEADER_SCHEME];
  }

  get url() {
    return this[kHeaders][HTTP2_HEADER_PATH];
  }

  set url(url) {
    this[kHeaders][HTTP2_HEADER_PATH] = url;
  }

  setTimeout(msecs, callback) {
    if (!this[kState].closed) {
      if (callback !== undefined) {
        validateFunction(callback, 'callback');
        this.on('timeout', callback);
      }
      this[kStream].setTimeout(msecs);
    }
    return this;
  }
}

function onStreamTrailersReady() {
  this.sendTrailers(this[kResponse][kTrailers] ?? { __proto__: null });
}

// A HEAD stream starts with its writable side finished, even if the
// client resets it before the response headers are sent.
function isResponseWritableFinished(stream) {
  return stream.writableFinished && stream.headersSent;
}

function onStreamCloseResponse() {
  const res = this[kResponse];

  if (res === undefined)
    return;

  const state = res[kState];

  if (this.headRequest !== state.headRequest) {
    // A headers-only HEAD response closes its stream as soon as the headers
    // are sent; defer to response.end() as HTTP/1 does. A stream that closed
    // before the response was sent was aborted and closes the response now.
    if (this.headersSent)
      return;
    state.headRequest = this.headRequest;
  }

  state.closed = true;
  state.destroyed = true;

  this[kProxySocket] = null;

  this.removeListener('wantTrailers', onStreamTrailersReady);
  this[kResponse] = undefined;

  if (isResponseWritableFinished(this))
    res.emit('finish');
  res.emit('close');
}

// Holds the headers of a response. Like `{ __proto__: null }` it inherits
// nothing, but V8 creates those literals in dictionary mode, which costs a hash
// table per response and makes every header access slower. HTTP/1 does the same,
// see OutgoingHeaders.
class ResponseHeaders {}
ObjectSetPrototypeOf(ResponseHeaders.prototype, null);
delete ResponseHeaders.prototype.constructor;

class Http2ServerResponse extends Stream {
  constructor(stream, options) {
    super(options);
    this[kState] = {
      closed: false,
      ending: false,
      finishing: false,
      hasTrailers: false,
      destroyed: false,
      headRequest: false,
      sendDate: true,
      statusCode: HTTP_STATUS_OK,
      sendingHeadersEmitted: false,
    };
    this[kHeaders] = new ResponseHeaders();
    this[kTrailers] = null;
    this[kStream] = stream;
    stream[kProxySocket] = null;
    stream[kResponse] = this;
    this.writable = true;
    this.req = stream[kRequest];
    stream.on('drain', onStreamDrain);
    stream.on('aborted', onStreamAbortedResponse);
    stream.on('close', onStreamCloseResponse);
    stream.on('wantTrailers', onStreamTrailersReady);
    stream.on('timeout', onStreamTimeout);
  }

  // User land modules such as finalhandler just check truthiness of this
  // but if someone is actually trying to use this for more than that
  // then we simply can't support such use cases
  get _header() {
    return this.headersSent;
  }

  get writableEnded() {
    const state = this[kState];
    return state.ending;
  }

  get finished() {
    const state = this[kState];
    return state.ending;
  }

  get closed() {
    return this[kState].closed;
  }

  get destroyed() {
    return this[kState].destroyed;
  }

  get socket() {
    // This is compatible with http1 which removes socket reference
    // only from ServerResponse but not IncomingMessage
    if (this[kState].closed)
      return undefined;

    const stream = this[kStream];
    const proxySocket = stream[kProxySocket];
    if (proxySocket === null)
      return stream[kProxySocket] = new Proxy(stream, proxySocketHandler);
    return proxySocket;
  }

  get connection() {
    return this.socket;
  }

  get stream() {
    return this[kStream];
  }

  get headersSent() {
    return this[kStream].headersSent;
  }

  get sendDate() {
    return this[kState].sendDate;
  }

  set sendDate(bool) {
    this[kState].sendDate = Boolean(bool);
  }

  get statusCode() {
    return this[kState].statusCode;
  }

  get writableCorked() {
    return this[kStream].writableCorked;
  }

  get writableHighWaterMark() {
    return this[kStream].writableHighWaterMark;
  }

  get writableObjectMode() {
    return this[kStream].writableObjectMode;
  }

  get writableFinished() {
    return isResponseWritableFinished(this[kStream]);
  }

  get writableLength() {
    return this[kStream].writableLength;
  }

  get writableNeedDrain() {
    return this[kStream].writableNeedDrain;
  }

  set statusCode(code) {
    code |= 0;
    if (code >= 100 && code < 200)
      throw new ERR_HTTP2_INFO_STATUS_NOT_ALLOWED();
    if (code < 100 || code > 599)
      throw new ERR_HTTP2_STATUS_INVALID(code);
    this[kState].statusCode = code;
  }

  setTrailer(name, value) {
    validateString(name, 'name');
    name = name.trim().toLowerCase();
    assertValidHeader(name, value);
    this[kTrailers] ??= { __proto__: null };
    this[kTrailers][name] = value;
    const state = this[kState];
    if (!state.hasTrailers) {
      state.hasTrailers = true;
      // If the response headers were already flushed with auto-empty
      // trailers enabled, tell the stream to hand the trailers back to JS.
      const stream = this[kStream];
      if (stream.headersSent)
        stream[kDisableAutoTrailers]();
    }
  }

  addTrailers(headers) {
    const keys = ObjectKeys(headers);
    let key = '';
    for (let i = 0; i < keys.length; i++) {
      key = keys[i];
      this.setTrailer(key, headers[key]);
    }
  }

  getHeader(name) {
    validateString(name, 'name');
    name = name.trim().toLowerCase();
    return this[kHeaders][name];
  }

  getHeaderNames() {
    return ObjectKeys(this[kHeaders]);
  }

  getHeaders() {
    const headers = { __proto__: null };
    const source = this[kHeaders];
    const keys = ObjectKeys(source);
    for (let index = 0; index < keys.length; index++) {
      const key = keys[index];
      headers[key] = source[key];
    }
    return headers;
  }

  hasHeader(name) {
    validateString(name, 'name');
    name = name.trim().toLowerCase();
    return ObjectHasOwn(this[kHeaders], name);
  }

  removeHeader(name) {
    validateString(name, 'name');
    if (this[kStream].headersSent)
      throw new ERR_HTTP2_HEADERS_SENT();

    name = name.trim().toLowerCase();

    if (name === 'date') {
      this[kState].sendDate = false;

      return;
    }

    delete this[kHeaders][name];
  }

  setHeader(name, value) {
    validateString(name, 'name');
    if (this[kStream].headersSent)
      throw new ERR_HTTP2_HEADERS_SENT();

    this[kSetHeader](name, value);
  }

  setHeaders(headers) {
    if (this[kStream].headersSent)
      throw new ERR_HTTP2_HEADERS_SENT();

    if (
      !headers ||
      ArrayIsArray(headers) ||
      typeof headers.keys !== 'function' ||
      typeof headers.get !== 'function'
    ) {
      throw new ERR_INVALID_ARG_TYPE('headers', ['Headers', 'Map'], headers);
    }

    // Headers object joins multiple cookies with a comma when using
    // the getter to retrieve the value,
    // unless iterating over the headers directly.
    // We also cannot safely split by comma.
    // To avoid setHeader overwriting the previous value we push
    // set-cookie values in array and set them all at once.
    let cookies = null;

    for (const { 0: key, 1: value } of headers) {
      if (key === 'set-cookie') {
        if (ArrayIsArray(value)) {
          cookies ??= [];
          cookies.push(...value);
        } else {
          cookies ??= [];
          cookies.push(value);
        }
        continue;
      }
      this.setHeader(key, value);
    }
    if (cookies != null) {
      this.setHeader('set-cookie', cookies);
    }
  }

  [kSetHeader](name, value) {
    name = name.trim().toLowerCase();
    assertValidHeader(name, value);

    if (!isConnectionHeaderAllowed(name, value)) {
      return;
    }

    if (name[0] === ':')
      assertValidPseudoHeader(name);
    else if (!checkIsHttpToken(name))
      this.destroy(new ERR_INVALID_HTTP_TOKEN('Header name', name));

    // Store a copy of an array value. appendHeader() pushes into the stored
    // array, which must not be the caller's (it may also be frozen).
    this[kHeaders][name] = ArrayIsArray(value) ? value.slice() : value;
  }

  appendHeader(name, value) {
    validateString(name, 'name');
    if (this[kStream].headersSent)
      throw new ERR_HTTP2_HEADERS_SENT();

    this[kAppendHeader](name, value);
  }

  [kAppendHeader](name, value) {
    name = name.trim().toLowerCase();
    assertValidHeader(name, value);

    if (!isConnectionHeaderAllowed(name, value)) {
      return;
    }

    if (name[0] === ':')
      assertValidPseudoHeader(name);
    else if (!checkIsHttpToken(name))
      this.destroy(new ERR_INVALID_HTTP_TOKEN('Header name', name));

    // Handle various possible cases the same as OutgoingMessage.appendHeader:
    const headers = this[kHeaders];
    if (headers === null || !headers[name]) {
      return this.setHeader(name, value);
    }

    if (!ArrayIsArray(headers[name])) {
      headers[name] = [headers[name]];
    }

    const existingValues = headers[name];
    if (ArrayIsArray(value)) {
      for (let i = 0, length = value.length; i < length; i++) {
        existingValues.push(value[i]);
      }
    } else {
      existingValues.push(value);
    }
  }

  get statusMessage() {
    statusMessageWarn();

    return '';
  }

  set statusMessage(msg) {
    statusMessageWarn();
  }

  flushHeaders() {
    const state = this[kState];
    if (!state.closed && !this[kStream].headersSent)
      this.writeHead(state.statusCode);
  }

  writeHead(statusCode, statusMessage, headers) {
    const state = this[kState];

    if (state.closed || this.stream.destroyed || this.stream.closed)
      return this;
    if (this[kStream].headersSent)
      throw new ERR_HTTP2_HEADERS_SENT();

    if (typeof statusMessage === 'string')
      statusMessageWarn();

    if (headers === undefined && typeof statusMessage === 'object')
      headers = statusMessage;

    let i;
    if (ArrayIsArray(headers)) {
      if (this[kHeaders]) {
        // Headers in obj should override previous headers but still
        // allow explicit duplicates. To do so, we first remove any
        // existing conflicts, then use appendHeader. This is the
        // slow path, which only applies when you use setHeader and
        // then pass headers in writeHead too.

        // We need to handle both the tuple and flat array formats, just
        // like the logic further below.
        if (headers.length && ArrayIsArray(headers[0])) {
          for (let n = 0; n < headers.length; n += 1) {
            const key = headers[n + 0][0];
            this.removeHeader(key);
          }
        } else {
          for (let n = 0; n < headers.length; n += 2) {
            const key = headers[n + 0];
            this.removeHeader(key);
          }
        }
      }

      // Append all the headers provided in the array:
      if (headers.length && ArrayIsArray(headers[0])) {
        for (i = 0; i < headers.length; i++) {
          const header = headers[i];
          this[kAppendHeader](header[0], header[1]);
        }
      } else {
        if (headers.length % 2 !== 0) {
          throw new ERR_INVALID_ARG_VALUE('headers', headers);
        }

        for (i = 0; i < headers.length; i += 2) {
          this[kAppendHeader](headers[i], headers[i + 1]);
        }
      }
    } else if (typeof headers === 'object') {
      const keys = ObjectKeys(headers);
      let key = '';
      for (i = 0; i < keys.length; i++) {
        key = keys[i];
        this[kSetHeader](key, headers[key]);
      }
    }

    state.statusCode = statusCode;

    // Pre-serialization hook mirroring the HTTP/1 'sendingHeaders' event:
    // listeners run synchronously right before the HEADERS frame is sent.
    if (this.listenerCount('sendingHeaders') > 0 &&
        !state.sendingHeadersEmitted) {
      state.sendingHeadersEmitted = true;
      this.emit('sendingHeaders');

      // A listener that flushed the headers itself re-entered writeHead(); the
      // guard stops a re-emit, but sending the HEADERS frame again is invalid.
      if (this[kStream].headersSent)
        throw new ERR_HTTP2_HEADERS_SENT();
    }

    this[kBeginSend]();

    return this;
  }

  cork() {
    this[kStream].cork();
  }

  uncork() {
    this[kStream].uncork();
  }

  write(chunk, encoding, cb) {
    const state = this[kState];

    if (typeof encoding === 'function') {
      cb = encoding;
      encoding = 'utf8';
    }

    let err;
    if (state.ending) {
      err = new ERR_STREAM_WRITE_AFTER_END();
    } else if (state.closed) {
      err = new ERR_HTTP2_INVALID_STREAM();
    } else if (state.destroyed) {
      return false;
    }

    if (err) {
      if (typeof cb === 'function')
        process.nextTick(cb, err);
      this.destroy(err);
      return false;
    }

    const stream = this[kStream];
    if (!stream.headersSent)
      this.writeHead(state.statusCode);
    return stream.write(chunk, encoding, cb);
  }

  end(chunk, encoding, cb) {
    const stream = this[kStream];
    const state = this[kState];

    if (typeof chunk === 'function') {
      cb = chunk;
      chunk = null;
    } else if (typeof encoding === 'function') {
      cb = encoding;
      encoding = 'utf8';
    }

    if ((state.closed || state.ending) &&
        state.headRequest === stream.headRequest) {
      if (typeof cb === 'function') {
        process.nextTick(cb);
      }
      return this;
    }

    // If the headers have not been flushed yet, they will be flushed below
    // as part of ending the response. In that case there is no further
    // opportunity to add trailers, so the trailers round trip can be
    // skipped entirely when none have been registered.
    state.finishing = true;

    if (chunk !== null && chunk !== undefined)
      this.write(chunk, encoding);

    state.headRequest = stream.headRequest;
    state.ending = true;

    if (typeof cb === 'function') {
      if (stream.writableEnded)
        this.once('finish', cb);
      else
        stream.once('finish', cb);
    }

    if (!stream.headersSent)
      this.writeHead(this[kState].statusCode);

    if (this[kState].closed || stream.destroyed)
      onStreamCloseResponse.call(stream);
    else
      stream.end();

    return this;
  }

  destroy(err) {
    if (this[kState].destroyed)
      return;

    this[kState].destroyed = true;
    this[kStream].destroy(err);
  }

  setTimeout(msecs, callback) {
    if (this[kState].closed)
      return;
    if (callback !== undefined) {
      validateFunction(callback, 'callback');
      this.on('timeout', callback);
    }
    this[kStream].setTimeout(msecs);
  }

  createPushResponse(headers, callback) {
    validateFunction(callback, 'callback');
    if (this[kState].closed) {
      process.nextTick(callback, new ERR_HTTP2_INVALID_STREAM());
      return;
    }
    this[kStream].pushStream(headers, {}, (err, stream, headers, options) => {
      if (err) {
        callback(err);
        return;
      }
      // Pushed streams have no Http2ServerRequest to install the stream
      // 'error' handler, so attach it here. Otherwise a peer refusing the
      // push (e.g. RST_STREAM with REFUSED_STREAM) would crash the process.
      stream.on('error', onStreamError);
      callback(null, new Http2ServerResponse(stream));
    });
  }

  [kBeginSend]() {
    const state = this[kState];
    const headers = this[kHeaders];
    headers[HTTP2_HEADER_STATUS] = state.statusCode;
    // Only wait for trailers if some have been registered, or if the
    // headers are flushed before the response is ended (in which case
    // trailers may still be added during streaming). Trailers added after
    // end() are dropped, matching HTTP/1 addTrailers() semantics.
    const waitForTrailers = state.hasTrailers || !state.finishing;
    const options = {
      endStream: state.ending,
      waitForTrailers,
      // When no trailers have been registered yet, let the native side
      // finish the stream on its own if none show up by the time the last
      // DATA frame is sent (see setTrailer()).
      [kAutoEmptyTrailers]: waitForTrailers && !state.hasTrailers,
      sendDate: state.sendDate,
    };
    this[kStream].respond(headers, options);
  }

  writeInformation(statusCode, headers, cb) {
    if (typeof statusCode !== 'number' ||
        statusCode < 100 || statusCode > 199) {
      throw new ERR_HTTP2_STATUS_INVALID(statusCode);
    }
    if (statusCode === 101) {
      throw new ERR_HTTP2_STATUS_INVALID(statusCode);
    }
    if (cb !== undefined)
      validateFunction(cb, 'callback');

    const stream = this[kStream];

    if (stream.headersSent || this[kState].closed)
      return false;

    const outHeaders = { __proto__: null };
    if (headers !== undefined && headers !== null) {
      validateObject(headers, 'headers');
      const keys = ObjectKeys(headers);
      for (let i = 0; i < keys.length; i++) {
        outHeaders[keys[i]] = headers[keys[i]];
      }
    }
    outHeaders[HTTP2_HEADER_STATUS] = statusCode;

    stream.additionalHeaders(outHeaders, cb);
    return true;
  }

  writeContinue(cb) {
    return this.writeInformation(HTTP_STATUS_CONTINUE, undefined, cb);
  }

  writeProcessing(cb) {
    return this.writeInformation(HTTP_STATUS_PROCESSING, undefined, cb);
  }

  writeEarlyHints(hints, cb) {
    validateObject(hints, 'hints');

    const headers = { __proto__: null };

    const linkHeaderValue = validateLinkHeaderValue(hints.link);

    for (const key of ObjectKeys(hints)) {
      if (key !== 'link') {
        const name = key.trim().toLowerCase();
        assertValidHeader(name, hints[key]);
        if (!checkIsHttpToken(name))
          throw new ERR_INVALID_HTTP_TOKEN('Header name', name);
        headers[name] = hints[key];
      }
    }

    if (linkHeaderValue.length === 0) {
      return false;
    }

    headers.Link = linkHeaderValue;

    return this.writeInformation(HTTP_STATUS_EARLY_HINTS, headers, cb);
  }
}

function onServerStream(ServerRequest, ServerResponse,
                        stream, headers, flags, rawHeaders) {
  const server = this;
  const request = new ServerRequest(stream, headers, undefined, rawHeaders);
  const response = new ServerResponse(stream);

  // Check for the CONNECT method
  const method = headers[HTTP2_HEADER_METHOD];
  if (method === 'CONNECT') {
    if (!server.emit('connect', request, response)) {
      response.statusCode = HTTP_STATUS_METHOD_NOT_ALLOWED;
      response.end();
    }
    return;
  }

  // Check for Expectations
  if (headers.expect !== undefined) {
    if (headers.expect === '100-continue') {
      if (server.listenerCount('checkContinue')) {
        server.emit('checkContinue', request, response);
      } else {
        response.writeContinue();
        server.emit('request', request, response);
      }
    } else if (server.listenerCount('checkExpectation')) {
      server.emit('checkExpectation', request, response);
    } else {
      response.statusCode = HTTP_STATUS_EXPECTATION_FAILED;
      response.end();
    }
    return;
  }

  server.emit('request', request, response);
}

module.exports = {
  onServerStream,
  Http2ServerRequest,
  Http2ServerResponse,
};
