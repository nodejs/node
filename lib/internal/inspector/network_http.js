'use strict';

const {
  ArrayIsArray,
  Boolean,
  DateNow,
  ObjectEntries,
  ObjectKeys,
  String,
  StringPrototypeIndexOf,
  StringPrototypeSlice,
  StringPrototypeSplit,
  StringPrototypeStartsWith,
  StringPrototypeToLowerCase,
  StringPrototypeTrim,
  Symbol,
} = primordials;

const {
  kInspectorRequestId,
  kResourceType,
  getMonotonicTime,
  getNextRequestId,
  registerDiagnosticChannels,
  sniffMimeType,
} = require('internal/inspector/network');
const {
  closeWebSocketSessionState,
  createWebSocketSessionState,
  dispatchWebSocketFrame,
  kMaxBufferedBytes,
  toWebSocketUrl,
} = require('internal/inspector/network_http_websocket');
const { Network } = require('inspector');
const { Buffer } = require('buffer');
const { kEmptyObject } = require('internal/util');
const {
  BoundedSlabBuffer,
  hasWebSocketHeader,
} = require('internal/http/websocket_frame_parser');
const { kWebSocketSkippedSeq } = require('internal/http/websocket_observer');
const { NetworkInitiator } = internalBinding('inspector');

const kRequestUrl = Symbol('kRequestUrl');
const kInitiator = Symbol('kInitiator');
const kIsWebSocketUpgrade = Symbol('kIsWebSocketUpgrade');
const kWebSocketState = Symbol('kWebSocketState');
const kWebSocketClosed = Symbol('kWebSocketClosed');
const kHandshakeTimestamp = Symbol('kHandshakeTimestamp');
const kHandshakeWallTime = Symbol('kHandshakeWallTime');
const kDeferredUpgradeCheck = Symbol('kDeferredUpgradeCheck');
const kPendingBodyBuffer = Symbol('kPendingBodyBuffer');
const kPendingBodyTimestamp = Symbol('kPendingBodyTimestamp');
const kPendingBodyFinished = Symbol('kPendingBodyFinished');
const kPendingBodyOverflow = Symbol('kPendingBodyOverflow');

let lazyClientSymbols;
function getClientSymbols() {
  lazyClientSymbols ??= require('internal/http/client');
  return lazyClientSymbols;
}

function getRequestAuthority(request) {
  return request[getClientSymbols().kAuthority];
}

function getRequestHandshakeSentTime(request) {
  return request[getClientSymbols().kHandshakeSentTime];
}

function isAbsoluteURLPath(path) {
  return typeof path === 'string' &&
    (StringPrototypeStartsWith(path, 'http://') ||
     StringPrototypeStartsWith(path, 'https://'));
}

function parseRawRequestHeaders(rawHeader) {
  const dict = { __proto__: null };
  if (typeof rawHeader !== 'string') {
    return dict;
  }
  const headerEnd = StringPrototypeIndexOf(rawHeader, '\r\n\r\n');
  const section = headerEnd === -1 ? rawHeader : StringPrototypeSlice(rawHeader, 0, headerEnd);
  const lines = StringPrototypeSplit(section, '\r\n');
  for (let i = 1; i < lines.length; i++) {
    const line = lines[i];
    const colon = StringPrototypeIndexOf(line, ':');
    if (colon <= 0) {
      continue;
    }
    const key = StringPrototypeToLowerCase(StringPrototypeTrim(StringPrototypeSlice(line, 0, colon)));
    const val = StringPrototypeTrim(StringPrototypeSlice(line, colon + 1));
    if (dict[key] === undefined) {
      dict[key] = val;
    } else if (ArrayIsArray(dict[key])) {
      dict[key].push(val);
    } else {
      dict[key] = [dict[key], val];
    }
  }
  return dict;
}

function getRequestHeadersObject(request) {
  const headers = request.getHeaders();
  if (ObjectKeys(headers).length > 0) {
    return headers;
  }
  if (typeof request._header === 'string' && request._header.length > 0) {
    return parseRawRequestHeaders(request._header);
  }
  return headers;
}

function getRequestURL(request, host) {
  if (isAbsoluteURLPath(request.path)) {
    return request.path;
  }
  const authority = host ?? getRequestAuthority(request) ?? request.host ?? '';
  return `${request.protocol}//${authority}${request.path}`;
}

// Convert a headers object (Map<string, number | string | string[]>) to a plain object (Map<string, string>).
const convertHeaderObject = (headers = kEmptyObject) => {
  // The 'host' header that contains the host and port of the URL.
  let host;
  let charset;
  let mimeType;
  const dict = {};
  for (const { 0: key, 1: value } of ObjectEntries(headers)) {
    const lowerCasedKey = StringPrototypeToLowerCase(key);
    if (lowerCasedKey === 'host') {
      host = value;
    }
    if (lowerCasedKey === 'content-type') {
      const result = sniffMimeType(value);
      charset = result.charset;
      mimeType = result.mimeType;
    }
    if (typeof value === 'string') {
      dict[key] = value;
    } else if (ArrayIsArray(value)) {
      if (lowerCasedKey === 'cookie') dict[key] = value.join('; ');
      // ChromeDevTools frontend treats 'set-cookie' as a special case
      // https://github.com/ChromeDevTools/devtools-frontend/blob/4275917f84266ef40613db3c1784a25f902ea74e/front_end/core/sdk/NetworkRequest.ts#L1368
      else if (lowerCasedKey === 'set-cookie') dict[key] = value.join('\n');
      else dict[key] = value.join(', ');
    } else {
      dict[key] = String(value);
    }
  }
  return [dict, host, charset, mimeType];
};

function shouldSkipHttpRequest(request) {
  return typeof request[kInspectorRequestId] !== 'string' ||
    request[kIsWebSocketUpgrade];
}

function isPotentialWebSocketUpgrade(request) {
  if (request[kIsWebSocketUpgrade]) {
    return true;
  }
  const upgradeHeader = request.getHeader('upgrade');
  if (upgradeHeader !== undefined) {
    return hasWebSocketHeader(upgradeHeader);
  }
  if (typeof request._header === 'string' && request._header.length > 0) {
    const rawHeaders = parseRawRequestHeaders(request._header);
    return hasWebSocketHeader(rawHeaders.upgrade);
  }
  return false;
}

function clearPendingBody(request) {
  request[kPendingBodyBuffer]?.clear();
  request[kPendingBodyBuffer] = undefined;
  request[kPendingBodyTimestamp] = undefined;
  request[kPendingBodyFinished] = false;
  request[kPendingBodyOverflow] = false;
}

function flushPendingBody(request) {
  const slab = request[kPendingBodyBuffer];
  const timestamp = request[kPendingBodyTimestamp] ?? getMonotonicTime();
  const finished = request[kPendingBodyFinished];
  const overflowed = request[kPendingBodyOverflow];
  const buffer = (!overflowed && slab !== undefined && slab.totalBytes > 0) ?
    slab.toBuffer() :
    null;
  clearPendingBody(request);

  // If the provisional body exceeded the staging cap, do not emit a misleading
  // empty completion marker; leave postData unavailable instead.
  if (overflowed) {
    return;
  }

  if (buffer !== null) {
    Network.dataSent({
      requestId: request[kInspectorRequestId],
      timestamp,
      dataLength: buffer.byteLength,
      data: buffer,
    });
  }

  if (finished) {
    Network.dataSent({
      requestId: request[kInspectorRequestId],
      finished: true,
    });
  }
}

function hasPendingBody(request) {
  return (request[kPendingBodyBuffer] !== undefined && request[kPendingBodyBuffer].totalBytes > 0) ||
    Boolean(request[kPendingBodyOverflow]);
}

/**
 * When a client request is created, assign its inspector request id.
 * @param {{ request: import('http').ClientRequest }} event
 */
function onClientRequestCreated({ request }) {
  request[kInspectorRequestId] = getNextRequestId();
  request[kInitiator] = new NetworkInitiator();
}

/**
 * Emit Network.requestWillBeSent once the request body state is known.
 * https://chromedevtools.github.io/devtools-protocol/1-3/Network/#event-requestWillBeSent
 * @param {import('http').ClientRequest} request
 * @param {boolean} hasPostData
 */
function emitRequestWillBeSent(request, hasPostData) {
  if (request[kRequestUrl] ||
      typeof request[kInspectorRequestId] !== 'string') {
    return;
  }

  const { 0: headers, 1: host, 2: charset } = convertHeaderObject(getRequestHeadersObject(request));
  const url = getRequestURL(request, host);
  request[kRequestUrl] = url;
  const initiator = request[kInitiator];
  request[kInitiator] = undefined;

  Network.requestWillBeSent({
    requestId: request[kInspectorRequestId],
    timestamp: getMonotonicTime(),
    wallTime: DateNow(),
    charset,
    initiator,
    request: {
      url,
      method: request.method,
      headers,
      hasPostData,
    },
  });
}

function watchDeferredUpgradeClose(request) {
  if (request[kDeferredUpgradeCheck]) {
    return;
  }
  request[kDeferredUpgradeCheck] = true;
  request.once('close', () => {
    if (request[kIsWebSocketUpgrade] || request[kRequestUrl]) {
      return;
    }
    if (request.res?.statusCode === 101 &&
        !request.upgradeOrConnect &&
        hasWebSocketHeader(request.res.headers?.upgrade)) {
      const hadBody = hasPendingBody(request);
      emitRequestWillBeSent(request, hadBody);
      flushPendingBody(request);
      Network.loadingFailed({
        requestId: request[kInspectorRequestId],
        timestamp: getMonotonicTime(),
        type: kResourceType.Other,
        errorText: 'WebSocket upgrade ignored: no upgrade listener',
      });
      return;
    }
    request[kInitiator] = undefined;
    clearPendingBody(request);
  });
}

/**
 * When a client request starts without a body, emit Network.requestWillBeSent.
 * Defer emitting for WebSocket upgrade requests until the outcome is known so
 * upgraded sockets are reported exclusively through Network.webSocket* events.
 * @param {{ request: import('http').ClientRequest }} event
 */
function onClientRequestStart({ request }) {
  if (isPotentialWebSocketUpgrade(request)) {
    const flushedTime = getRequestHandshakeSentTime(request);
    request[kHandshakeTimestamp] = flushedTime?.[0] ?? getMonotonicTime();
    request[kHandshakeWallTime] = flushedTime?.[1] ?? (DateNow() / 1000);
    watchDeferredUpgradeClose(request);
    return;
  }
  emitRequestWillBeSent(request, false);
}

/**
 * When a client request upgrades to WebSocket, emit the WebSocket creation,
 * handshake request/response, and close lifecycle events.
 * @param {{
 *   request: import('http').ClientRequest,
 *   response: import('http').IncomingMessage,
 *   socket: import('net').Socket,
 * }} event
 */
function onClientRequestUpgrade({ request, response, socket }) {
  if (typeof request[kInspectorRequestId] !== 'string') {
    request[kInspectorRequestId] = getNextRequestId();
  }

  request[kIsWebSocketUpgrade] = true;
  clearPendingBody(request);

  const { 0: headers, 1: host } = convertHeaderObject(getRequestHeadersObject(request));
  const url = request[kRequestUrl] ?? getRequestURL(request, host);
  request[kRequestUrl] = url;

  const initiator = request[kInitiator];
  request[kInitiator] = undefined;

  const flushedTime = getRequestHandshakeSentTime(request);
  const handshakeTimestamp = flushedTime?.[0] ?? request[kHandshakeTimestamp] ?? getMonotonicTime();
  const handshakeWallTime = flushedTime?.[1] ?? request[kHandshakeWallTime] ?? (DateNow() / 1000);

  const { 0: responseHeaders } = convertHeaderObject(response.headers);
  const wsState = createWebSocketSessionState(response.headers);
  request[kWebSocketState] = wsState;

  Network.webSocketCreated({
    requestId: request[kInspectorRequestId],
    url: toWebSocketUrl(url),
    initiator,
  });
  Network.webSocketWillSendHandshakeRequest({
    requestId: request[kInspectorRequestId],
    timestamp: handshakeTimestamp,
    wallTime: handshakeWallTime,
    request: {
      headers,
    },
  });
  Network.webSocketHandshakeResponseReceived({
    requestId: request[kInspectorRequestId],
    timestamp: getMonotonicTime(),
    response: {
      status: response.statusCode,
      statusText: response.statusMessage ?? '',
      headers: responseHeaders,
    },
  });

  socket[kWebSocketClosed] = false;
  socket.once('close', () => {
    if (socket[kWebSocketClosed]) {
      return;
    }
    socket[kWebSocketClosed] = true;
    closeWebSocketSessionState(wsState);
    Network.webSocketClosed({
      requestId: request[kInspectorRequestId],
      timestamp: getMonotonicTime(),
    });
  });
}

function onWebSocketFrameSent(event) {
  const { request } = event;
  if (!request[kIsWebSocketUpgrade]) {
    return;
  }
  dispatchWebSocketFrame(
    request[kInspectorRequestId],
    request[kWebSocketState],
    'sent',
    event,
    Network.webSocketFrameSent,
    request[kWebSocketSkippedSeq],
  );
}

function onWebSocketFrameReceived(event) {
  const { request } = event;
  if (!request[kIsWebSocketUpgrade]) {
    return;
  }
  dispatchWebSocketFrame(
    request[kInspectorRequestId],
    request[kWebSocketState],
    'received',
    event,
    Network.webSocketFrameReceived,
    request[kWebSocketSkippedSeq],
  );
}

/**
 * When a client request errors, emit Network.loadingFailed event.
 * https://chromedevtools.github.io/devtools-protocol/1-3/Network/#event-loadingFailed
 * @param {{ request: import('http').ClientRequest, error: any }} event
 */
function onClientRequestError({ request, error }) {
  if (shouldSkipHttpRequest(request)) {
    return;
  }
  const hadBody = hasPendingBody(request);
  emitRequestWillBeSent(request, hadBody);
  flushPendingBody(request);
  Network.loadingFailed({
    requestId: request[kInspectorRequestId],
    timestamp: getMonotonicTime(),
    type: kResourceType.Other,
    errorText: error.message,
  });
}

/**
 * When a chunk of the request body is being sent, cache it until
 * `getRequestPostData` request.
 * https://chromedevtools.github.io/devtools-protocol/1-3/Network/#method-getRequestPostData
 * @param {{ request: import('http').ClientRequest, chunk: Uint8Array | string, encoding?: string }} event
 */
function onClientRequestBodyChunkSent({ request, chunk, encoding }) {
  if (shouldSkipHttpRequest(request)) {
    return;
  }

  const buffer = typeof chunk === 'string' ?
    Buffer.from(chunk, encoding ?? undefined) :
    chunk;

  if (!request[kRequestUrl] && isPotentialWebSocketUpgrade(request)) {
    watchDeferredUpgradeClose(request);
    if (!request[kPendingBodyOverflow]) {
      request[kPendingBodyBuffer] ??= new BoundedSlabBuffer(kMaxBufferedBytes);
      request[kPendingBodyTimestamp] ??= getMonotonicTime();
      if (!request[kPendingBodyBuffer].append(buffer)) {
        request[kPendingBodyOverflow] = true;
        request[kPendingBodyBuffer] = undefined;
      }
    }
    return;
  }

  emitRequestWillBeSent(request, true);

  // The native request-body cache synchronously copies the bytes, so there is
  // no need to copy Buffer or Uint8Array chunks before passing them to it.
  Network.dataSent({
    requestId: request[kInspectorRequestId],
    timestamp: getMonotonicTime(),
    dataLength: buffer.byteLength,
    data: buffer,
  });
}

/**
 * Mark a request body as fully sent.
 * @param {{ request: import('http').ClientRequest }} event
 */
function onClientRequestBodySent({ request }) {
  if (shouldSkipHttpRequest(request)) {
    return;
  }

  if (!request[kRequestUrl] && isPotentialWebSocketUpgrade(request)) {
    request[kPendingBodyFinished] = true;
    return;
  }

  Network.dataSent({
    requestId: request[kInspectorRequestId],
    finished: true,
  });
}

/**
 * When a chunk of the response body is received, cache the raw bytes until
 * `getResponseBody` request.
 * https://chromedevtools.github.io/devtools-protocol/1-3/Network/#method-getResponseBody
 * @param {{ request: import('http').ClientRequest, chunk: Uint8Array }} event
 */
function onClientResponseBodyChunkReceived({ request, chunk }) {
  if (shouldSkipHttpRequest(request)) {
    return;
  }

  Network.dataReceived({
    requestId: request[kInspectorRequestId],
    timestamp: getMonotonicTime(),
    dataLength: chunk.byteLength,
    encodedDataLength: chunk.byteLength,
    data: chunk,
  });
}

/**
 * When response headers are received, emit Network.responseReceived event.
 * https://chromedevtools.github.io/devtools-protocol/1-3/Network/#event-responseReceived
 * @param {{ request: import('http').ClientRequest, error: any }} event
 */
function onClientResponseFinish({ request, response }) {
  if (shouldSkipHttpRequest(request)) {
    return;
  }
  const hadBody = hasPendingBody(request);
  emitRequestWillBeSent(request, hadBody);
  flushPendingBody(request);

  const { 0: headers, 2: charset, 3: mimeType } = convertHeaderObject(response.headers);

  Network.responseReceived({
    requestId: request[kInspectorRequestId],
    timestamp: getMonotonicTime(),
    type: kResourceType.Other,
    response: {
      url: request[kRequestUrl],
      status: response.statusCode,
      statusText: response.statusMessage ?? '',
      headers,
      mimeType,
      charset,
    },
  });

  // Wait until the response body is consumed by user code.
  response.once('end', () => {
    Network.loadingFinished({
      requestId: request[kInspectorRequestId],
      timestamp: getMonotonicTime(),
    });
  });
}

module.exports = registerDiagnosticChannels([
  ['http.client.request.created', onClientRequestCreated],
  ['http.client.request.start', onClientRequestStart],
  ['http.client.request.upgrade', onClientRequestUpgrade],
  ['http.client.request.bodyChunkSent', onClientRequestBodyChunkSent],
  ['http.client.request.bodySent', onClientRequestBodySent],
  ['http.client.request.error', onClientRequestError],
  ['http.client.response.bodyChunkReceived', onClientResponseBodyChunkReceived],
  ['http.client.response.finish', onClientResponseFinish],
  ['websocket.client.frameSent', onWebSocketFrameSent],
  ['websocket.client.frameReceived', onWebSocketFrameReceived],
]);
