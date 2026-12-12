'use strict';

// The ServerResponse interface of the Fetch Server API.
// https://fetch-server.proposal.wintertc.org/#serverresponse

const {
  ArrayPrototypeIncludes,
  ArrayPrototypePush,
  ArrayPrototypePushApply,
  JSONStringify,
  ObjectDefineProperties,
  ObjectFreeze,
  PromisePrototypeThen,
  PromiseReject,
  PromiseResolve,
  PromiseWithResolvers,
  RegExpPrototypeExec,
  SafeSet,
  StringPrototypeToLowerCase,
  SymbolAsyncIterator,
  SymbolIterator,
  SymbolToStringTag,
  Uint8Array,
} = primordials;

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
    ERR_INVALID_STATE,
    ERR_INVALID_THIS,
    ERR_OUT_OF_RANGE,
  },
} = require('internal/errors');

const {
  customInspectSymbol: kInspect,
  kEnumerableProperty,
  kEmptyObject,
} = require('internal/util');

const { inspect } = require('internal/util/inspect');

const {
  isAnyArrayBuffer,
  isArrayBufferView,
} = require('internal/util/types');

const {
  converters,
} = require('internal/webidl');

const {
  markPromiseAsHandled,
} = internalBinding('util');

const {
  AsyncSequenceSource,
  BytesSource,
  LazySource,
  ReadableStreamSource,
  copyBufferSource,
  createAsyncIterator,
  createAsyncIteratorPrototype,
  splitSource,
} = require('internal/http/serve/body');

const {
  convertHeadersInit,
  copyList,
  createServerHeaders,
  getHeaderList,
  listContains,
  listDelete,
  listGet,
  toByteString,
} = require('internal/http/serve/headers');
const {
  isObject,
  splitList,
} = require('internal/http/serve/util');

let encoder;
function encodeUtf8(string) {
  encoder ??= new (require('internal/encoding').TextEncoder)();
  return encoder.encode(string);
}

let undici;
function lazyUndici() {
  undici ??= require('internal/deps/undici/undici');
  return undici;
}

let readableStreamHelpers;
function lazyReadableStream() {
  readableStreamHelpers ??= require('internal/webstreams/readablestream');
  return readableStreamHelpers;
}

let isBlobFn;
function isBlob(value) {
  isBlobFn ??= require('internal/blob').isBlob;
  return isBlobFn(value);
}

let URLSearchParamsCtor;
function isURLSearchParams(value) {
  URLSearchParamsCtor ??= require('internal/url').URLSearchParams;
  return value instanceof URLSearchParamsCtor;
}

function isFormData(value) {
  return value instanceof lazyUndici().FormData;
}

function isReadableStream(value) {
  return lazyReadableStream().isReadableStream(value);
}

const kNullBodyStatuses = [101, 103, 204, 205, 304];
const kDecodedEncodings = new SafeSet(['gzip', 'x-gzip', 'deflate', 'br', 'zstd']);
const kRedirectStatuses = [301, 302, 303, 307, 308];
// reason-phrase = 1*( HTAB / SP / VCHAR / obs-text )
const kReasonPhraseRegExp = /^[\t\x20-\x7e\x80-\xff]+$/;
// The characters of a URI-reference (RFC 3986 Section 4.1).
const kUriReferenceRegExp =
  /^(?:[A-Za-z0-9\-._~:/?#[\]@!$&'()*+,;=]|%[0-9A-Fa-f]{2})*$/;

// =============================================================================
// Trailer state (Section 9.4)
// =============================================================================

class TrailerState {
  list = [];
  state = 'pending';
  error = undefined;
  waiters = [];

  settle() {
    const waiters = this.waiters;
    this.waiters = [];
    for (let i = 0; i < waiters.length; i++) waiters[i]();
  }

  // Returns a promise that settles once the state leaves "pending".
  wait() {
    if (this.state !== 'pending') return PromiseResolve();
    const { promise, resolve } = PromiseWithResolvers();
    ArrayPrototypePush(this.waiters, resolve);
    return promise;
  }

  complete(list) {
    if (this.state !== 'pending') return;
    this.list = list;
    this.state = 'complete';
    this.settle();
  }

  fail(error) {
    if (this.state !== 'pending') return;
    this.error = error;
    this.state = 'errored';
    this.settle();
  }
}

// The trailer state of a response without trailers. A complete state is
// never changed, so one is shared by all such responses.
const kNoTrailers = new TrailerState();
kNoTrailers.state = 'complete';
ObjectFreeze(kNoTrailers.list);
ObjectFreeze(kNoTrailers);

function completeTrailerState() {
  return kNoTrailers;
}

function getDeclaredTrailers(headerList) {
  const value = listGet(headerList, 'trailer');
  if (value === null) return [];
  const declared = splitList(value);
  for (let i = 0; i < declared.length; i++) {
    declared[i] = StringPrototypeToLowerCase(declared[i]);
  }
  return declared;
}

/**
 * Processes a trailers init (Section 9.4).
 * @param {TrailerState} state
 * @param {Array} headerList The response's header list.
 * @param {Promise<any>} trailersPromise
 */
function processTrailersInit(state, headerList, trailersPromise) {
  PromisePrototypeThen(trailersPromise, (init) => {
    let trailers;
    try {
      trailers = convertHeadersInit(init, 'trailers');
    } catch (err) {
      state.fail(err);
      return;
    }
    const declared = getDeclaredTrailers(headerList);
    const filtered = [];
    for (let i = 0; i < trailers.length; i++) {
      if (ArrayPrototypeIncludes(declared,
                                 StringPrototypeToLowerCase(trailers[i][0]))) {
        ArrayPrototypePush(filtered, trailers[i]);
      }
    }
    state.complete(filtered);
  }, (reason) => {
    state.fail(reason);
  });
}

// =============================================================================
// Extracting a body (Section 9.3)
// =============================================================================

function isAsyncSequence(value) {
  if (!isObject(value)) {
    return false;
  }
  return typeof value[SymbolAsyncIterator] === 'function' ||
         typeof value[SymbolIterator] === 'function';
}

/**
 * Extracts a response body from a ServerBodyInit (Section 9.3).
 * @param {any} object
 * @returns {{ source: object, type: string|null }}
 */
function extractBody(object) {
  if (isReadableStream(object)) {
    const { isReadableStreamLocked } = lazyReadableStream();
    if (isReadableStreamLocked(object) ||
        require('internal/streams/utils').isDisturbed(object)) {
      throw new ERR_INVALID_STATE.TypeError(
        'The ReadableStream is locked or disturbed');
    }
    return { source: new ReadableStreamSource(object), type: null };
  }
  if (isBlob(object)) {
    const type = object.type;
    return {
      source: new LazySource(async () => {
        return new BytesSource(new Uint8Array(await object.arrayBuffer()));
      }),
      type: type === '' ? null : type,
    };
  }
  if (isAnyArrayBuffer(object) || isArrayBufferView(object)) {
    return { source: new BytesSource(copyBufferSource(object)), type: null };
  }
  if (isFormData(object)) {
    const response = new (lazyUndici().Response)(object);
    return {
      source: new ReadableStreamSource(response.body),
      type: response.headers.get('content-type'),
    };
  }
  if (isURLSearchParams(object)) {
    return {
      source: new BytesSource(encodeUtf8(`${object}`)),
      type: 'application/x-www-form-urlencoded;charset=UTF-8',
    };
  }
  if (typeof object !== 'string' && isAsyncSequence(object)) {
    return { source: new AsyncSequenceSource(object), type: null };
  }
  return {
    source: new BytesSource(encodeUtf8(converters.DOMString(object))),
    type: 'text/plain;charset=UTF-8',
  };
}

// =============================================================================
// ServerResponse
// =============================================================================

const kAsyncIteratorPrototype = createAsyncIteratorPrototype('ServerResponse');

let getResponseState;
let isServerResponse;

const kCreate = {};

// A converted ServerResponseInit. A class rather than an object literal with
// __proto__, which is much slower to create.
class ResponseInit {
  constructor(headers, status, statusText, trailers) {
    this.headers = headers;
    this.status = status;
    this.statusText = statusText;
    this.trailers = trailers;
  }
}

const kStatusConversion = {
  __proto__: kEmptyObject,
  enforceRange: true,
  prefix: 'Failed to construct \'ServerResponse\'',
  context: 'status',
};

function convertInit(init) {
  if (init == null) {
    return new ResponseInit(undefined, 200, '', undefined);
  }
  if (!isObject(init)) {
    throw new ERR_INVALID_ARG_TYPE('init', 'Object', init);
  }
  // Web IDL dictionaries are converted in lexicographic order of members.
  const { headers, status, statusText, trailers } = init;
  return new ResponseInit(
    (headers !== undefined) ? convertHeadersInit(headers) : undefined,
    (status === undefined) ? 200 :
      converters['unsigned short'](status, kStatusConversion),
    (statusText === undefined) ? '' : toByteString(statusText, 'statusText'),
    (trailers !== undefined) ? PromiseResolve(trailers) : undefined);
}

/**
 * Initializes a server response (Section 9.1).
 * @param {object} state
 * @param {object} init A converted ServerResponseInit.
 * @param {{ source: object, type: string|null }|null} bodyWithType
 */
function initializeResponse(state, init, bodyWithType) {
  if (init.status < 200 || init.status > 599) {
    throw new ERR_OUT_OF_RANGE('init.status', '>= 200 and <= 599', init.status);
  }
  if (init.statusText !== '' &&
      RegExpPrototypeExec(kReasonPhraseRegExp, init.statusText) === null) {
    throw new ERR_INVALID_ARG_VALUE('init.statusText', init.statusText,
                                    'must match the reason-phrase production');
  }
  state.status = init.status;
  state.statusText = init.statusText;
  const list = getHeaderList(state.headers);
  if (init.headers !== undefined) {
    for (let i = 0; i < init.headers.length; i++) {
      ArrayPrototypePush(list, init.headers[i]);
    }
  }
  if (bodyWithType !== null) {
    if (ArrayPrototypeIncludes(kNullBodyStatuses, state.status)) {
      throw new ERR_INVALID_ARG_VALUE('init.status', state.status,
                                      'cannot have a body');
    }
    state.body = bodyWithType.source;
    if (bodyWithType.type !== null && !listContains(list, 'content-type')) {
      ArrayPrototypePush(list, ['Content-Type', bodyWithType.type]);
    }
  }
  if (init.trailers !== undefined) {
    state.trailerState = new TrailerState();
    processTrailersInit(state.trailerState, list, init.trailers);
  } else {
    state.trailerState = completeTrailerState();
  }
}

class ServerResponse {
  #state;

  static {
    getResponseState = (response) => response.#state;
    isServerResponse = (value) => {
      return value != null && typeof value === 'object' && #state in value;
    };
  }

  constructor(body = null, init = undefined) {
    if (body === kCreate) {
      // Create a server response (Section 9).
      this.#state = createState();
      return;
    }
    // Web IDL converts the arguments before running the constructor steps.
    const convertedInit = convertInit(init);
    this.#state = createState();
    let bodyWithType = null;
    if (body != null) {
      bodyWithType = extractBody(body);
    }
    initializeResponse(this.#state, convertedInit, bodyWithType);
  }

  static error() {
    const response = new ServerResponse(kCreate);
    const state = response.#state;
    state.type = 'error';
    state.status = 0;
    state.trailerState = completeTrailerState();
    return response;
  }

  static redirect(url, status = 302) {
    url = converters.USVString(url, {
      __proto__: kEmptyObject,
      prefix: 'Failed to execute \'redirect\' on \'ServerResponse\'',
      context: 'url',
    });
    status = converters['unsigned short'](status, {
      __proto__: kEmptyObject,
      enforceRange: true,
      prefix: 'Failed to execute \'redirect\' on \'ServerResponse\'',
      context: 'status',
    });
    if (RegExpPrototypeExec(kUriReferenceRegExp, url) === null) {
      throw new ERR_INVALID_ARG_VALUE('url', url,
                                      'must be a valid URI-reference');
    }
    if (!ArrayPrototypeIncludes(kRedirectStatuses, status)) {
      throw new ERR_OUT_OF_RANGE('status', 'a redirect status', status);
    }
    const response = new ServerResponse(kCreate);
    const state = response.#state;
    state.status = status;
    ArrayPrototypePush(getHeaderList(state.headers), ['Location', url]);
    state.trailerState = completeTrailerState();
    return response;
  }

  static json(data, init = undefined) {
    const convertedInit = convertInit(init);
    const json = JSONStringify(data);
    if (json === undefined) {
      throw new ERR_INVALID_ARG_VALUE('data', data,
                                      'cannot be serialized to JSON');
    }
    const response = new ServerResponse(kCreate);
    initializeResponse(response.#state, convertedInit, {
      source: new BytesSource(encodeUtf8(json)),
      type: 'application/json',
    });
    return response;
  }

  static from(response) {
    const { Response } = lazyUndici();
    if (!(response instanceof Response)) {
      throw new ERR_INVALID_ARG_TYPE('response', 'Response', response);
    }
    const type = response.type;
    if (type === 'opaque' || type === 'opaqueredirect') {
      throw new ERR_INVALID_ARG_VALUE('response', response,
                                      'must not be an opaque response');
    }
    if (response.bodyUsed || response.body?.locked) {
      throw new ERR_INVALID_STATE.TypeError('Response body is unusable');
    }
    const result = new ServerResponse(kCreate);
    const state = result.#state;
    if (type === 'error') {
      state.type = 'error';
      state.status = 0;
      state.trailerState = completeTrailerState();
      return result;
    }
    state.status = response.status;
    state.statusText = response.statusText;
    const list = getHeaderList(state.headers);
    for (const { 0: name, 1: value } of response.headers) {
      ArrayPrototypePush(list, [name, value]);
    }
    // Bodies obtained from fetch() have been decoded according to their
    // Content-Encoding.
    if (response.url !== '' && listContains(list, 'content-encoding')) {
      const encoding = StringPrototypeToLowerCase(
        listGet(list, 'content-encoding'));
      if (kDecodedEncodings.has(encoding)) {
        listDelete(list, 'content-encoding');
        listDelete(list, 'content-length');
      }
    }
    if (response.body !== null) {
      state.body = new ReadableStreamSource(response.body);
    }
    const trailers = response.trailers;
    if (trailers != null) {
      state.trailerState = new TrailerState();
      processTrailersInit(state.trailerState, list, PromiseResolve(trailers));
    } else {
      state.trailerState = completeTrailerState();
    }
    return result;
  }

  get type() {
    return checkThis(this).type;
  }

  get url() {
    checkThis(this);
    return '';
  }

  get redirected() {
    checkThis(this);
    return false;
  }

  get status() {
    return checkThis(this).status;
  }

  get ok() {
    const { status } = checkThis(this);
    return status >= 200 && status <= 299;
  }

  get statusText() {
    return checkThis(this).statusText;
  }

  get headers() {
    return checkThis(this).headers;
  }

  get trailers() {
    const state = checkThis(this);
    if (state.trailersPromise === null) {
      const { promise, resolve, reject } = PromiseWithResolvers();
      state.trailersPromise = promise;
      markPromiseAsHandled(promise);
      const trailerState = state.trailerState;
      PromisePrototypeThen(trailerState.wait(), () => {
        if (trailerState.state === 'complete') {
          resolve(createServerHeaders(copyList(trailerState.list), 'immutable'));
        } else {
          reject(trailerState.error);
        }
      });
    }
    return state.trailersPromise;
  }

  clone() {
    const state = checkThis(this);
    if (isUnusable(state)) {
      throw new ERR_INVALID_STATE.TypeError('ServerResponse body is unusable');
    }
    const clone = new ServerResponse(kCreate);
    const cloneState = clone.#state;
    cloneState.type = state.type;
    cloneState.status = state.status;
    cloneState.statusText = state.statusText;
    const cloneList = getHeaderList(cloneState.headers);
    const list = getHeaderList(state.headers);
    ArrayPrototypePushApply(cloneList, copyList(list));
    cloneState.trailerState = state.trailerState;
    if (state.body !== null) {
      const { 0: first, 1: second } = splitSource(state.body);
      state.body = first;
      cloneState.body = second;
    }
    return clone;
  }

  values() {
    return createBodyIterator(checkThis(this));
  }

  [kInspect](depth, options) {
    if (depth < 0) return 'ServerResponse {}';
    const state = this.#state;
    const opts = {
      __proto__: kEmptyObject,
      ...options,
      depth: options.depth == null ? null : options.depth - 1,
    };
    return `ServerResponse ${inspect({
      type: state.type,
      status: state.status,
      statusText: state.statusText,
      headers: state.headers,
      bodyUsed: state.bodyReader !== null,
    }, opts)}`;
  }
}

// The internal state of a ServerResponse. A class rather than an object
// literal with __proto__, which is much slower to create.
class ResponseState {
  type = 'default';
  status = 200;
  statusText = '';
  headers = createServerHeaders();
  body = null;
  bodyReader = null;
  bodyEnded = false;
  trailerState = kNoTrailers;
  trailersPromise = null;
}

function createState() {
  return new ResponseState();
}

function checkThis(self) {
  if (!isServerResponse(self)) {
    throw new ERR_INVALID_THIS('ServerResponse');
  }
  return getResponseState(self);
}

function isUnusable(state) {
  return state.body !== null && state.bodyReader !== null;
}

/**
 * Acquires an iterator over the body of a ServerResponse (Section 9.3). The first
 * iterator obtained becomes the body reader; any later one rejects on next().
 * @param {object} state
 * @returns {object}
 */
function createBodyIterator(state) {
  let iterator;
  const next = () => {
    if (iterator !== state.bodyReader) {
      return PromiseReject(new ERR_INVALID_STATE.TypeError(
        'The ServerResponse body has already been read'));
    }
    if (state.body === null) return PromiseResolve(null);
    return PromisePrototypeThen(state.body.read(), (batch) => {
      if (batch === null) state.bodyEnded = true;
      return batch;
    }, (err) => {
      state.bodyEnded = true;
      throw err;
    });
  };
  const returnSteps = (reason) => {
    if (iterator === state.bodyReader && state.body !== null &&
        !state.bodyEnded) {
      state.bodyEnded = true;
      state.body.close(reason);
    }
  };
  iterator = createAsyncIterator(kAsyncIteratorPrototype, next, returnSteps);
  state.bodyReader ??= iterator;
  return iterator;
}

/**
 * Internal reader used by the implementation to send a response body.
 * @param {ServerResponse} response
 * @returns {object} An object with read() and close(reason) methods.
 */
// The body reader of a response that is being sent (Section 9.6).
class BodyReader {
  #state;

  constructor(state) {
    this.#state = state;
  }

  read() {
    const state = this.#state;
    if (state.body === null || state.bodyEnded) return PromiseResolve(null);
    return PromisePrototypeThen(state.body.read(), (batch) => {
      if (batch === null) state.bodyEnded = true;
      return batch;
    }, (err) => {
      state.bodyEnded = true;
      throw err;
    });
  }

  close(reason) {
    const state = this.#state;
    if (state.body === null || state.bodyEnded) return;
    state.bodyEnded = true;
    state.body.close(reason);
  }

  // Returns the whole body if it is held as bytes, and undefined otherwise.
  takeBytes() {
    const state = this.#state;
    const body = state.body;
    if (body === null || state.bodyEnded || !(body instanceof BytesSource)) {
      return undefined;
    }
    state.bodyEnded = true;
    return body.take();
  }
}

/**
 * Acquires the body reader of a ServerResponse that is being sent.
 * @param {ServerResponse} response
 * @returns {BodyReader}
 */
function acquireBodyReader(response) {
  const state = getResponseState(response);
  const reader = new BodyReader(state);
  state.bodyReader = reader;
  return reader;
}

function isResponseUnusable(response) {
  return isUnusable(getResponseState(response));
}

ObjectDefineProperties(ServerResponse.prototype, {
  type: kEnumerableProperty,
  url: kEnumerableProperty,
  redirected: kEnumerableProperty,
  status: kEnumerableProperty,
  ok: kEnumerableProperty,
  statusText: kEnumerableProperty,
  headers: kEnumerableProperty,
  trailers: kEnumerableProperty,
  clone: kEnumerableProperty,
  values: kEnumerableProperty,
  // eslint-disable-next-line node-core/avoid-prototype-pollution
  [SymbolAsyncIterator]: {
    __proto__: kEmptyObject,
    configurable: true,
    writable: true,
    value: ServerResponse.prototype.values,
  },
  // eslint-disable-next-line node-core/avoid-prototype-pollution
  [SymbolToStringTag]: {
    __proto__: kEmptyObject,
    configurable: true,
    value: 'ServerResponse',
  },
});

ObjectDefineProperties(ServerResponse, {
  error: kEnumerableProperty,
  redirect: kEnumerableProperty,
  json: kEnumerableProperty,
  from: kEnumerableProperty,
});

module.exports = {
  ServerResponse,
  acquireBodyReader,
  getDeclaredTrailers,
  getResponseState,
  isResponseUnusable,
  isServerResponse,
};
