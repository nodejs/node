'use strict';

const {
  ArrayBuffer,
  ArrayBufferIsView,
  DataView,
  DataViewPrototypeGetBuffer,
  DataViewPrototypeGetByteLength,
  DataViewPrototypeGetByteOffset,
  Number,
  ObjectDefineProperties,
  PromiseResolve,
  Symbol,
  SymbolAsyncIterator,
  TypedArrayPrototypeGetBuffer,
  TypedArrayPrototypeGetByteLength,
  TypedArrayPrototypeGetByteOffset,
  Uint8Array,
  globalThis: primordialGlobalThis,
} = primordials;

const { DOMException } = primordialGlobalThis;

const {
  codes: {
    ERR_INVALID_ARG_TYPE,
  },
} = require('internal/errors');
const { drainableProtocol } = require('internal/streams/iter/types');
const { ReadableStream } = require('internal/webstreams/readablestream');
const { WritableStream } = require('internal/webstreams/writablestream');
const { logger } = require('internal/webtransport/common/utils');
const {
  WebTransportError,
  lazyWebTransportException,
  mapTransportError,
  normalizeStreamErrorCode,
} = require('internal/webtransport/common/error');
const { canByteStream } = require('internal/webtransport/common/features');

// === SHARED WEBTRANSPORT COMMON CODE ===

/** @type {unique symbol} */
const kSendGroupId = Symbol('kSendGroupId');

const pid = typeof process !== 'undefined' ? process.pid : 0;
const log = logger(`webtransport:http3wtstream(${pid})`);

/**
 * @param {any} reason
 * @returns {number}
 */
function extractStreamErrorCode(reason) {
  let code = 0;
  if (reason instanceof WebTransportError && reason.streamErrorCode !== null) {
    code = reason.streamErrorCode;
  }
  if (code < 0) return 0;
  if (code > 4294967295) return 4294967295;
  return code;
}

/** @type {unique symbol} */
const kErrorReceiveStream = Symbol('kErrorReceiveStream');
/** @type {unique symbol} */
const kErrorSendStream = Symbol('kErrorSendStream');

/**
 * @typedef {(this: NativeWebTransportStream, error: any) => void} OnStreamErrorCallback
 */

/**
 * @typedef {object} MinimalStreamWriter
 * @property {(chunk: Uint8Array | Uint8Array[]) => boolean} writeSync
 *   Synchronously writes a chunk to the underlying stream.
 * @property {(arg0: { errorcode: number }) => unknown} fail Fails the writer with the given error code.
 * @property {() => number} endSync Synchronously ends the writer.
 * @property {() => number} end Ends the writer.
 */

/**
 * @typedef {object} StreamWriter
 * @property {(chunk: Uint8Array | Uint8Array[]) => boolean} writeSync
 *   Synchronously writes a chunk to the underlying stream.
 * @property {(arg0: { errorcode: number }) => unknown} fail Fails the writer with the given error code.
 * @property {(chunk: Uint8Array[] | Uint8Array | string, options?: { signal?: AbortSignal }) => Promise<void>} write
 *   Asynchronously writes a chunk to the underlying stream.
 * @property {(options?: { signal?: AbortSignal }) => Promise<number>} end Asynchronously ends the writer.
 * @property {() => number} endSync Synchronously ends the writer.
 */

/**
 * Native NativeWebTransportStream
 * matches node.js QuicStream in properties
 * @typedef {object} NativeWebTransportStream
 * @property {StreamWriter | MinimalStreamWriter} writer Writer interface for sending data on the stream.
 * @property {'bidi' | 'uni'} direction Direction of the stream (`'bidi'` or `'uni'`).
 * @property {boolean} pending Whether the stream is still pending opening.
 * @property {Promise<void>} opened Promise that resolves when the stream is opened.
 * @property {bigint} [sendGroupId] Identifier of the send group associated with this stream.
 * @property {number} [sendOrder] Priority send order of this stream.
 * @property {bigint | undefined} [id] Unique stream identifier.
 * @property {(args: { sendOrder: number, sendGroupId: bigint }) => void} updateSendOrderAndGroup
 *   Updates the stream's send order and send group ID.
 * @property {(code: number) => void} stopSending Requests the peer stop sending with the given error code.
 * @property {(code: number) => void} resetStream Resets the sending side of this stream with the given error code.
 * @property {OnStreamErrorCallback} onreset Callback invoked when the stream is reset by the peer.
 * @property {OnStreamErrorCallback} onstopsending Callback invoked when the peer sends STOP_SENDING.
 * @property {(this: NativeWebTransportStream, sessionid: bigint | null) => void} [onsessionid]
 *   Callback invoked when the WebTransport session ID is received.
 * @property {(this: NativeWebTransportStream, headers: object) => void} [onheaders]
 *   Callback invoked when HTTP/3 headers are received on the stream.
 * @property {(option?: { reason?: string, code?: number }) => void} destroy Destroys the underlying stream.
 * @property {{ bytesReceived: bigint, bytesSent: bigint, maxOffsetAcknowledged?: bigint }} [stats]
 *   Low-level byte counters for the stream.
 */

/**
 * @typedef {object} WebTransportSendStreamStats
 * @property {number} bytesWritten The total number of bytes the application has successfully written to the stream.
 * @property {number} bytesSent Progress indicator of application bytes written that have been sent at least once.
 * @property {number} bytesAcknowledged
 *   Progress indicator of application bytes written that have been acknowledged by the server.
 */

/**
 * @typedef {object} WebTransportSendGroup
 * @property {() => Promise<WebTransportSendStreamStats>} getStats
 *   Returns send statistics aggregated over streams in this send group.
 */

/**
 * @typedef {WritableStream<Uint8Array> & {
 *   sendGroup: WebTransportSendGroup | null,
 *   sendOrder: number,
 *   getStats: () => Promise<WebTransportSendStreamStats>
 * }} WebTransportSendStream
 */

/**
 * @typedef {object} WebTransportReceiveStreamStats
 * @property {number} bytesReceived Total number of bytes the user agent has received from the server on this stream.
 * @property {number} bytesRead The total number of bytes the application has successfully read from the stream.
 */

/**
 * @typedef {ReadableStream<Uint8Array> & {
 *   getStats: () => Promise<WebTransportReceiveStreamStats>
 * }} WebTransportReceiveStream
 */

/**
 * @typedef {import('./session.js').StreamControl} StreamControl
 */

class HttpWTStream {
  #inner = {
    __proto__: null,
    /** @type {NativeWebTransportStream|undefined} */
    strobj: undefined,
    /** @type {StreamControl|undefined} */
    parentobj: undefined,
    /** @type {WebTransportSendGroup | null} */
    sendGroup: null,
    /** @type {number} */
    sendOrder: 0,
    /** @type {boolean} */
    bidirectional: true,
    /** @type {boolean} */
    incoming: false,
    closed: false,
    writableclosed: false,
    readableclosed: false,
    bytesRead: 0,
    bytesWritten: 0,
    /** @type {WebTransportReceiveStream|undefined} */
    readable: undefined,
    /** @type {WebTransportSendStream|undefined} */
    writable: undefined,
    /** @type {WritableStreamDefaultController|undefined} */
    writableController: undefined,
    /** @type {ReadableByteStreamController|ReadableStreamController<Uint8Array>|undefined} */
    readableController: undefined,
  };

  /**
   * @param {object} args
   * @param {NativeWebTransportStream} args.object
   * @param {StreamControl} args.parentobj
   * @param {boolean} args.bidirectional
   * @param {boolean} args.incoming
   * @param {WebTransportSendGroup | null | undefined} args.sendGroup
   * @param {number} args.sendOrder
   */
  constructor(args) {
    const inner = this.#inner;
    // The internal object uses node.js compatible callbacks,
    // instead of direct calls to the js obj
    const strobj = args.object;
    const webstrobj = this;
    // TODO copy the callbacks over
    strobj.onstopsending = function(code) {
      // on stopsending start
      let parentcleanup = true;
      const parentstate = inner.parentobj?.state;
      if (
        parentstate === 'closed' ||
        parentstate === 'failed' ||
        typeof parentstate === 'undefined'
      ) {
        log('no parent cleanup as parent was closed or failed');
        parentcleanup = false;
      }
      // stop sending
      if (webstrobj.writable) {
        if (parentcleanup) inner.parentobj?.removeSendStream(webstrobj);
        if (!inner.writableclosed) {
          inner.writableclosed = true;
          const errorCode = normalizeStreamErrorCode(code);
          inner.writableController?.error(
            lazyWebTransportException('StopSending with code:' + (errorCode ?? 0), {
              source: 'stream',
              streamErrorCode: errorCode,
            }),
          );
        }
      } else {
        log.error('stopSending without writable');
      }
      // onstopsending end
    };
    strobj.onreset = function(code) {
      // on reset start
      let parentcleanup = true;
      const parentstate = inner.parentobj?.state;
      if (
        parentstate === 'closed' ||
        parentstate === 'failed' ||
        typeof parentstate === 'undefined'
      ) {
        log('no parent cleanup as parent was closed or failed');
        parentcleanup = false;
      }
      // reset stream
      if (webstrobj.readable) {
        if (parentcleanup) inner.parentobj?.removeReceiveStream(webstrobj);
        if (!inner.readableclosed) {
          inner.readableclosed = true;
          const errorCode = normalizeStreamErrorCode(code);
          inner.readableController?.error(
            lazyWebTransportException('Resetstream with code:' + (errorCode ?? 0), {
              source: 'stream',
              streamErrorCode: errorCode,
            }),
          );
        }
      } else {
        log.error('resetStream without readable');
      }
      // on reset end
    };
    inner.strobj = strobj;

    inner.parentobj = args.parentobj;
    inner.bidirectional = args.bidirectional;
    inner.incoming = args.incoming;
    inner.closed = false;

    inner.sendGroup = args.sendGroup ?? null;
    inner.sendOrder = args.sendOrder;

    function updateSendOrderAndGroup() {
      strobj.updateSendOrderAndGroup({
        sendOrder: inner.sendOrder,
        // 0n is reserved for no sendgroup
        // @ts-ignore kSendGroupId is internal
        sendGroupId: inner.sendGroup?.[kSendGroupId] || 0n,
      });
    };

    if (inner.bidirectional || inner.incoming) {
      /**
       * @type {AsyncIterator<Uint8Array<ArrayBufferLike>[]>}
       */
      let readiterator;
      /**
       * @type {Promise<IteratorResult<Uint8Array<ArrayBufferLike>[]>> | undefined}
       */
      let readiteratorFirst;
      const readableopts = {
        start: (/** @type {ReadableByteStreamController} */ controller) => {
          inner.readableController = controller;
          // @ts-ignore
          readiterator = strobj[SymbolAsyncIterator]();
          readiteratorFirst = readiterator.next();
        },
        pull: async (
          /** @type {ReadableByteStreamController} */ controller,
        ) => {
          if (inner.readableclosed) {
            return PromiseResolve();
          }
          let readprom;
          if (!readiteratorFirst) {
            readprom = readiterator.next();
          } else {
            readprom = readiteratorFirst;
            readiteratorFirst = undefined;
          }
          let value;
          let done;
          try {
            ;({ value, done } = await readprom);
          } catch (err) {
            const mappedErr = mapTransportError(err, {
              state: inner.parentobj?.state,
              closedAs: 'session',
              fallbackMessage: 'Stream error',
              fallback: 'stream',
            });
            throw mappedErr;
          }
          if (value)
            for (const chunk of value) {
              inner.bytesRead += TypedArrayPrototypeGetByteLength(chunk);
              controller.enqueue(chunk);
            }
          if (done) controller.close();
        },
        cancel: (/** @type {any} */ reason) => {
          const code = extractStreamErrorCode(reason);
          inner.readableclosed = true;
          inner.parentobj?.removeReceiveStream(this);
          strobj.stopSending(code);
        }, // Note type bytes will detach the array buffers, we can not allow this.
      };

      if (!canByteStream) {
        // @ts-ignore
        delete readableopts.type;
      }
      /** @type {WebTransportReceiveStream} */
      // @ts-expect-error `getStats` property is missing from ReadableStream
      const readable = new ReadableStream(
        // @ts-ignore
        readableopts,
      );
      readable.getStats = () => {
        return PromiseResolve({
          bytesReceived: Number(strobj.stats?.bytesReceived ?? 0n),
          bytesRead: inner.bytesRead,
        });
      };
      // @ts-ignore
      inner.readable = readable;
      inner.parentobj.addReceiveStream(this);
    }
    if (inner.bidirectional || !inner.incoming) {
      inner.writableclosed = false;
      /** @type {StreamWriter|MinimalStreamWriter} */
      let writer;
      // @ts-expect-error `getStats` property is missing from WritableStream
      inner.writable = new WritableStream(
        {
          start: (/** @type {any} */ controller) => {
            inner.writableController = controller;
            writer = strobj.writer;
          },
          write: async (/** @type {any} */ chunk) => {
            if (inner.writableclosed) {
              return PromiseResolve();
            }
            let wchunk;
            if (chunk instanceof ArrayBuffer) {
              wchunk = new Uint8Array(chunk);
            } else if (ArrayBufferIsView(chunk)) {
              if (chunk instanceof Uint8Array) {
                wchunk = chunk;
              } else if (chunk instanceof DataView) {
                wchunk = new Uint8Array(
                  DataViewPrototypeGetBuffer(chunk),
                  DataViewPrototypeGetByteOffset(chunk),
                  DataViewPrototypeGetByteLength(chunk),
                );
              } else {
                wchunk = new Uint8Array(
                  TypedArrayPrototypeGetBuffer(chunk),
                  TypedArrayPrototypeGetByteOffset(chunk),
                  TypedArrayPrototypeGetByteLength(chunk),
                );
              }
            } else {
              throw new ERR_INVALID_ARG_TYPE('chunk', 'BufferSource', chunk);
            }
            const byteLength = TypedArrayPrototypeGetByteLength(wchunk);
            if (byteLength === 0) {
              return;
            }
            try {
              while (!writer.writeSync(wchunk)) {
                // @ts-ignore
                const drainable = writer[drainableProtocol]();
                if (drainable) await drainable;
              }
              inner.bytesWritten += byteLength;
              if (inner.sendGroup) {
                inner.parentobj?.addSendGroupBytesWritten(
                  inner.sendGroup,
                  byteLength,
                );
              }
            } catch (err) {
              const mappedErr = mapTransportError(err, {
                state: inner.parentobj?.state,
                closedAs: 'session',
                fallbackMessage: 'Stream error',
                fallback: 'stream',
              });
              throw mappedErr;
            }
          },
          close: async () => {
            if (inner.writableclosed) {
              return PromiseResolve();
            }
            inner.writableclosed = true;
            try {
              const res = writer.endSync();
              if (res < 0) {
                await writer.end();
              }
            } catch (err) {
              const mappedErr = mapTransportError(err, {
                state: inner.parentobj?.state,
                closedAs: 'session',
                fallbackMessage: 'Stream error',
                fallback: 'stream',
              });
              throw mappedErr;
            } finally {
              inner.parentobj?.removeSendStream(this);
            }
          },
          abort: (/** @type {any} */ reason) => {
            if (inner.writableclosed) {
              return PromiseResolve();
            }
            inner.writableclosed = true;
            const code = extractStreamErrorCode(reason);
            inner.parentobj?.removeSendStream(this);
            strobj.resetStream(code);
            writer.fail({ errorcode: code });
          },
        },
        { highWaterMark: 4 },
      );

      this.writable.getStats = () => {
        return PromiseResolve({
          bytesWritten: inner.bytesWritten,
          bytesSent: Number(strobj.stats?.bytesSent ?? 0n),
          bytesAcknowledged: Number(strobj.stats?.maxOffsetAcknowledged ?? 0n),
        });
      };
      ObjectDefineProperties(inner.writable, {
        sendOrder: {
          __proto__: null,
          get: () => {
            return inner.sendOrder;
          },
          /**
           * @param {number} value
           */
          set: (value) => {
            if (value !== inner.sendOrder) {
              inner.sendOrder = value;
              updateSendOrderAndGroup();
            }
          },
        },
        sendGroup: {
          __proto__: null,
          get: () => {
            return inner.sendGroup;
          },
          /**
           * @param {WebTransportSendGroup | null} value
           */
          set: (value) => {
            if (value !== null && !inner.parentobj?.hasSendGroup(value)) {
              throw new DOMException(
                'sendGroup does not belong to this WebTransport session',
                'InvalidStateError',
              );
            }
            if (value !== inner.sendGroup) {
              inner.sendGroup = value;
              updateSendOrderAndGroup();
            }
          },
        },
      });
      inner.parentobj.addSendStream(this);
    }
  }

  /** @param { WebTransportError} wterror */
  [kErrorReceiveStream](wterror) {
    const inner = this.#inner;
    if (!inner.readableclosed && inner.readableController) {
      inner.readableController.error(wterror);
    }
  }

  /** @param { WebTransportError} wterror */
  [kErrorSendStream](wterror) {
    const inner = this.#inner;
    if (!inner.writableclosed && inner.writableController) {
      inner.writableController.error(wterror);
    }
  }

  /** @type {WebTransportSendStream} */
  get writable() {
    const inner = this.#inner;
    // @ts-ignore This is ok, as for bidi stream we will always return a stream,
    // otherwise this is not the right interface and will never face anyone outside the lib
    return inner.writable;
  }

  /** @type {WebTransportReceiveStream} */
  get readable() {
    const inner = this.#inner;
    // @ts-ignore This is ok, as for bidi stream we will always return a stream,
    // otherwise this is not the right interface and will never face anyone outside the lib
    return inner.readable;
  }
}

module.exports = {
  HttpWTStream,
  kErrorReceiveStream,
  kErrorSendStream,
  kSendGroupId,
};
