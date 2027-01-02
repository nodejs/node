'use strict';

const {
  MathTrunc,
  Number,
  NumberIsNaN,
  ObjectDefineProperty,
  RangeError,
  SafeSet,
  StringPrototypeStartsWith,
  SymbolToStringTag,
  TypeError,
  globalThis: primordialGlobalThis,
} = primordials;

const {
  validateDictionary,
  validateOneOf,
} = require('internal/validators');

/** @type {typeof globalThis.DOMException} */
const DOMException = primordialGlobalThis.DOMException;

// === SHARED WEBTRANSPORT COMMON CODE ===

/**
 * @typedef {'stream' | 'session'} WebTransportErrorSource
 */

/**
 * @typedef {object} WebTransportErrorOptions
 * @property {WebTransportErrorSource} [source] The source of the error (`'stream'` or `'session'`).
 * @property {number | null} [streamErrorCode] The application protocol error code for the stream, if any.
 */

class WebTransportErrorPolyfill extends DOMException {
  /** @type {WebTransportErrorSource} */
  #source;
  /** @type {number | null} */
  #streamErrorCode;

  /**
   * @param {string} [message]
   * @param {WebTransportErrorOptions} [options]
   */
  constructor(
    message = '',
    options = /** @type {WebTransportErrorOptions} */ ({ __proto__: null }),
  ) {
    validateDictionary(options, 'options');
    super(message, 'WebTransportError');

    const source = options?.source ?? 'stream';
    validateOneOf(source, 'options.source', ['stream', 'session']);
    this.#source = source;
    if (
      options?.streamErrorCode !== undefined &&
      options?.streamErrorCode !== null
    ) {
      const code = Number(options.streamErrorCode);
      if (NumberIsNaN(code) || code < 0) {
        this.#streamErrorCode = 0;
      } else if (code > 4294967295) {
        this.#streamErrorCode = 4294967295;
      } else {
        this.#streamErrorCode = MathTrunc(code);
      }
    } else {
      this.#streamErrorCode = null;
    }
  }

  get [SymbolToStringTag]() {
    return 'WebTransportError';
  }

  /** @returns {WebTransportErrorSource} */
  get source() {
    return this.#source;
  }

  /** @returns {number | null} */
  get streamErrorCode() {
    return this.#streamErrorCode;
  }
}

/** @type {typeof WebTransportErrorPolyfill} */
const WebTransportError = WebTransportErrorPolyfill;

const CLOSED_TRANSPORT_ERROR_CODES = new SafeSet([
  'ERR_INVALID_STATE',
  'ERR_QUIC_CONNECTION_FAILED',
  'ERR_QUIC_ENDPOINT_CLOSED',
  'ERR_QUIC_STREAM_ABORTED',
  'ERR_QUIC_TRANSPORT_ERROR',
  'ERR_QUIC_APPLICATION_ERROR',
  'ERR_QUIC_VERSION_NEGOTIATION_ERROR',
]);

const STREAM_LIMIT_ERROR_CODES = new SafeSet([
  'ERR_QUIC_OPEN_STREAM_FAILED',
  'ERR_CAPSULE_WEBTRANSPORT_OPEN_STREAM_FAILED',
]);

/**
 * @param {any} code
 * @returns {number | null}
 */
function normalizeStreamErrorCode(code) {
  if (typeof code !== 'number' || NumberIsNaN(code)) return null;
  if (code < 0) return 0;
  if (code > 4294967295) return 4294967295;
  return MathTrunc(code);
}

/**
 * @param {any} err
 * @returns {boolean}
 */
function isClosedTransportError(err) {
  if (isStreamLimitError(err)) return false;
  if (CLOSED_TRANSPORT_ERROR_CODES.has(err?.code)) return true;
  if (
    typeof err?.message === 'string' &&
    (err.message === 'quicheSession is not set' ||
      StringPrototypeStartsWith(err.message, 'quicheSession not set'))
  ) {
    return true;
  }
  return false;
}

/**
 * @param {any} err
 * @returns {boolean}
 */
function isStreamLimitError(err) {
  return (
    STREAM_LIMIT_ERROR_CODES.has(err?.code) ||
    err?.message === 'Opening stream failed' ||
    (err?.code === 'ERR_INVALID_STATE' &&
      err?.message === 'No new stream available within flow control')
  );
}

/**
 * @param {string} baseMessage
 * @param {any} err
 * @returns {string}
 */
function formatErrorDetail(baseMessage, err) {
  const code = typeof err?.code === 'string' ? err.code : '';
  const msg = typeof err?.message === 'string' ? err.message : '';
  if (code && msg) return `${baseMessage} (${code}: ${msg})`;
  if (msg) return `${baseMessage} (${msg})`;
  if (code) return `${baseMessage} (${code})`;
  return baseMessage;
}

/**
 * @template {Error} T
 * @param {T} error
 * @param {any} cause
 * @returns {T}
 */
function withCause(error, cause) {
  if (cause !== undefined) {
    ObjectDefineProperty(error, 'cause', {
      __proto__: null,
      value: cause,
      enumerable: false,
      configurable: true,
      writable: true,
    });
  }
  return error;
}

/**
 * Creates a DOMException with formatted underlying error details and non-enumerable cause.
 * @param {string} baseMessage
 * @param {string} name
 * @param {any} [cause]
 * @returns {DOMException}
 */
function createDOMException(baseMessage, name, cause) {
  return withCause(
    new DOMException(formatErrorDetail(baseMessage, cause), name),
    cause,
  );
}

/**
 * Maps transport-level errors to spec-compliant DOMException / WebTransportError,
 * preserving diagnostic details and original cause.
 * @param {any} err
 * @param {object} options
 * @param {string | undefined} options.state
 * @param {string} [options.closedMessage]
 * @param {'InvalidStateError' | 'session'} [options.closedAs]
 * @param {string} [options.fallbackMessage]
 * @param {'stream' | 'session' | 'rethrow'} [options.fallback]
 * @returns {Error}
 */
function mapTransportError(err, options) {
  if (
    err instanceof WebTransportError ||
    err instanceof DOMException ||
    err instanceof TypeError ||
    err instanceof RangeError
  ) {
    return err;
  }
  const {
    state,
    closedMessage = 'Session is closed',
    closedAs = 'InvalidStateError',
    fallbackMessage = 'Transport error',
    fallback = 'rethrow',
  } = options;
  if (state === 'closed' || state === 'failed' || isClosedTransportError(err)) {
    const error =
      closedAs === 'session' ?
        lazyWebTransportException(formatErrorDetail(closedMessage, err), {
          source: 'session',
        }) :
        new DOMException(
          formatErrorDetail(closedMessage, err),
          'InvalidStateError',
        );
    return withCause(error, err);
  }
  if (fallback === 'rethrow') return err;
  return withCause(
    lazyWebTransportException(formatErrorDetail(fallbackMessage, err), {
      source: fallback,
      streamErrorCode:
        fallback === 'stream' ? normalizeStreamErrorCode(err?.errorCode) : null,
    }),
    err,
  );
}

/**
 * @param {string} [message]
 * @param {WebTransportErrorOptions} [options]
 * @returns {WebTransportErrorPolyfill}
 */
function lazyWebTransportException(message, options) {
  // eslint-disable-next-line no-restricted-syntax
  return new WebTransportError(message, options);
}

module.exports = {
  WebTransportError,
  lazyWebTransportException,
  normalizeStreamErrorCode,
  isClosedTransportError,
  isStreamLimitError,
  createDOMException,
  mapTransportError,
};
