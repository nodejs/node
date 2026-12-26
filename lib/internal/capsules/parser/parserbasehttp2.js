'use strict';

const {
  ArrayPrototypePush,
  ArrayPrototypeShift,
  BigInt,
  MathMax,
  Number,
  PromisePrototypeThen,
  SymbolAsyncIterator,
  SymbolFor,
  Uint8Array,
} = primordials;

const { setTimeout, clearTimeout } = require('timers');
const { ParserBase } = require('internal/capsules/parser/parserbase');

// === SHARED CAPSULE CODE ===

/**
 * @typedef {import('node:http2').Http2Stream} Http2Stream
 * @typedef {import('node:net').Socket} Socket
 * @typedef {import('./webtransportcapsules.js').CapsuleSink} CapsuleSink
 */

/**
 * @typedef {{
 *   canWrite: boolean | null,
 *   writeSync: (chunk: Uint8Array) => boolean,
 *   writevSync?: (chunks: Uint8Array[]) => boolean,
 *   endSync: () => number,
 *   end: () => Promise<number>,
 *   fail: (reason?: any) => void,
 * }} QuicStreamWriterLike
 */

/**
 * Structural interface matching Node.js `node:quic` QuicStream.
 * @typedef {AsyncIterable<Uint8Array[]> & {
 *   writer: QuicStreamWriterLike,
 *   closed: Promise<void>,
 *   destroyed: boolean,
 *   onerror: ((error: any) => void) | undefined,
 *   onreset: ((error: any) => void) | undefined,
 *   onstopsending: ((error: any) => void) | undefined,
 *   destroy: (error?: any, options?: { code?: bigint | number, reason?: string }) => void,
 *   resetStream: (code?: bigint | number) => void,
 *   stopSending: (code?: bigint | number) => void,
 *   session?: { stats?: { smoothedRtt?: bigint } } | null,
 * }} QuicStreamLike
 */

/**
 * @typedef {{ stream: Http2Stream | Socket | QuicStreamLike }} ParserHttp2Init
 */

/** @type {symbol | undefined} */
let quicDrainableProtocol;

/**
 * Lazily resolves Node's drainableProtocol symbol from `node:stream/iter`.
 * @returns {symbol}
 */
function getQuicDrainableProtocol() {
  if (quicDrainableProtocol === undefined) {
    /** @type {symbol} */
    let sym;
    try {
      // @ts-ignore - node:stream/iter is not yet in @types/node
      const streamIter = require('node:stream/iter');
      sym =
        streamIter.drainableProtocol || SymbolFor('Stream.drainableProtocol');
    } catch {
      sym = SymbolFor('Stream.drainableProtocol');
    }
    quicDrainableProtocol = sym;
  }
  return quicDrainableProtocol;
}

/**
 * Checks whether a stream object is a Node.js QuicStream (iter-based)
 * rather than a classic Duplex stream (Http2Stream / Socket).
 * @param {any} stream
 * @returns {stream is QuicStreamLike}
 */
function isQuicStream(stream) {
  return (
    typeof stream === 'object' &&
    stream !== null &&
    typeof stream.write !== 'function' &&
    typeof stream[SymbolAsyncIterator] === 'function' &&
    typeof stream.resetStream === 'function'
  );
}

class ParserBaseHttp2 extends ParserBase {
  #inner = {
    /** @type {QuicStreamWriterLike | undefined} */
    quicWriter: undefined,
    /** @type {Array<{ chunks: Uint8Array[], end: boolean, callback?: () => void }>} */
    quicWriteQueue: [],
    quicDraining: false,
    quicReadStarted: false,
    quicClosedNotified: false,
    quicWriteEnded: false,
    /** @type {ReturnType<typeof setTimeout> | undefined} */
    quicCloseTimer: undefined,
  };

  /**
   * @param {ParserHttp2Init} stream
   */
  constructor({ stream }) {
    super();
    this.stream = stream;
    this.isQuic = isQuicStream(stream);
    const parser = this;

    if (this.isQuic) {
      const qstream = /** @type {QuicStreamLike} */ (stream);
      qstream.onerror = function(error) {
        parser.#notifyQuicClose(
          Number(error?.errorCode ?? 0),
          error ? `${error}` : '',
        );
      };

      qstream.onreset = function(error) {
        parser.#notifyQuicClose(
          Number(error?.errorCode ?? 0),
          error ? `${error}` : '',
        );
      };

      qstream.onstopsending = function(error) {
        parser.#notifyQuicClose(
          Number(error?.errorCode ?? 0),
          error ? `${error}` : '',
        );
      };

      if (qstream.closed) {
        PromisePrototypeThen(
          qstream.closed,
          function() {
            parser.#notifyQuicClose(0, '');
          },
          function(/** @type {any} */ error) {
            parser.#notifyQuicClose(
              Number(error?.errorCode ?? 0),
              error ? `${error}` : '',
            );
          },
        );
      }
      return;
    }

    const dstream = /** @type {Http2Stream | Socket} */ (stream);

    dstream.on('readable', function() {
      let data;
      while ((data = dstream.read()) !== null) {
        parser.parseData([data]);
      }
    });

    dstream.on('end', function() {
      // readable end
    });

    dstream.on(
      'error',
      /**
       * @param {Error} error
       */
      function(error) {
        // readable error
        parser.capsSink?.receiveClose(
          // @ts-ignore
          dstream.rstCode ?? 0,
          error.toString(),
        );
      },
    );

    dstream.on('drain', function() {
      // Writable, can write more data
      parser.blocked = false;
      parser.capsSink?.drainWrites();
    });

    dstream.on('close', function() {
      // writable close
      // @ts-ignore
      parser.capsSink?.receiveClose(dstream.rstCode ?? 0, '');
    });
  }

  /**
   * @param {CapsuleSink} capsuleSink
   */
  setCapsuleSink(capsuleSink) {
    super.setCapsuleSink(capsuleSink);
    const inner = this.#inner;
    if (this.isQuic && !inner.quicReadStarted) {
      inner.quicReadStarted = true;
      this.#startQuicReadLoop();
    }
  }

  /**
   * @param {number} code
   * @param {string} reason
   */
  #notifyQuicClose(code, reason) {
    const inner = this.#inner;
    if (inner.quicCloseTimer !== undefined) {
      clearTimeout(inner.quicCloseTimer);
      inner.quicCloseTimer = undefined;
    }
    if (inner.quicClosedNotified) return;
    inner.quicClosedNotified = true;
    this.capsSink?.receiveClose(code, reason);
  }

  async #startQuicReadLoop() {
    const qstream = /** @type {QuicStreamLike} */ (this.stream);
    try {
      for await (const chunks of qstream) {
        if (chunks && chunks.length > 0) {
          this.parseData(chunks);
        }
      }
      // readable end
    } catch (/** @type {any} */ error) {
      this.#notifyQuicClose(
        Number(error?.errorCode ?? 0),
        error ? `${error}` : '',
      );
    }
  }

  /**
   * @returns {QuicStreamWriterLike | undefined}
   */
  #getQuicWriter() {
    if (!this.isQuic) return undefined;
    const inner = this.#inner;
    if (inner.quicWriter === undefined) {
      const qstream = /** @type {QuicStreamLike} */ (this.stream);
      if (qstream.destroyed) return undefined;
      inner.quicWriter = qstream.writer;
    }
    return inner.quicWriter;
  }

  /**
   * Attempts a synchronous write of chunks to a QuicStream writer.
   * Mutates `chunks` only when falling back to per-chunk `writeSync`.
   * @param {QuicStreamWriterLike} writer
   * @param {Uint8Array[]} chunks
   * @returns {boolean}
   */
  #tryQuicWriteSync(writer, chunks) {
    if (chunks.length === 0) return true;
    if (typeof writer.writevSync === 'function') {
      return writer.writevSync(chunks);
    }
    while (chunks.length > 0) {
      if (!writer.writeSync(chunks[0])) {
        return false;
      }
      ArrayPrototypeShift(chunks);
    }
    return true;
  }

  async #drainQuicWrites() {
    const inner = this.#inner;
    if (inner.quicDraining) return;
    inner.quicDraining = true;
    const writer = this.#getQuicWriter();
    if (!writer) {
      inner.quicDraining = false;
      return;
    }
    const drainSym = getQuicDrainableProtocol();
    let shouldDrainSink = false;
    try {
      while (inner.quicWriteQueue.length > 0 || writer.canWrite === false) {
        if (inner.quicWriteQueue.length > 0) {
          const entry = inner.quicWriteQueue[0];
          if (
            entry.chunks.length > 0 &&
            !this.#tryQuicWriteSync(writer, entry.chunks)
          ) {
            // @ts-ignore - drainableProtocol symbol access
            const drainable = writer[drainSym]?.();
            if (!drainable) {
              inner.quicWriteQueue.length = 0;
              return;
            }
            await drainable;
            continue;
          }
          ArrayPrototypeShift(inner.quicWriteQueue);
          if (entry.end) {
            const res = writer.endSync();
            if (res < 0) {
              await writer.end();
            }
          }
          entry.callback?.();
        } else {
          // @ts-ignore - drainableProtocol symbol access
          const drainable = writer[drainSym]?.();
          if (!drainable) return;
          await drainable;
        }
      }
      if (writer.canWrite === true) {
        shouldDrainSink = true;
      }
    } catch (/** @type {any} */ error) {
      inner.quicWriteQueue.length = 0;
      this.#notifyQuicClose(
        Number(error?.errorCode ?? 0),
        error ? `${error}` : '',
      );
    } finally {
      inner.quicDraining = false;
    }
    if (shouldDrainSink) {
      this.blocked = false;
      this.capsSink?.drainWrites();
    }
  }

  /**
   * Writes chunks to the underlying stream without ending it.
   * @param {Uint8Array[]} chunks
   * @param {() => void} [callback]
   * @returns {boolean} True if backpressured/blocked.
   */
  writeStreamChunks(chunks, callback) {
    if (!this.stream) return false;
    if (this.isQuic) {
      const inner = this.#inner;
      const writer = this.#getQuicWriter();
      if (!writer || inner.quicWriteEnded) return true;
      if (
        inner.quicWriteQueue.length === 0 &&
        this.#tryQuicWriteSync(writer, chunks)
      ) {
        callback?.();
        if (writer.canWrite === false) {
          this.blocked = true;
          this.#drainQuicWrites();
          return true;
        }
        return false;
      }
      ArrayPrototypePush(inner.quicWriteQueue, {
        chunks,
        end: false,
        callback,
      });
      this.blocked = true;
      this.#drainQuicWrites();
      return true;
    }

    const dstream = /** @type {Http2Stream | Socket} */ (this.stream);
    let blocked = false;
    for (let i = 0; i < chunks.length; i++) {
      const cb = i === chunks.length - 1 ? callback : undefined;
      blocked = !dstream.write(chunks[i], cb) || blocked;
    }
    if (blocked) this.blocked = true;
    return blocked;
  }

  /**
   * Writes final chunks and ends the writable side of the underlying stream.
   * @param {Uint8Array[]} chunks
   * @param {() => void} [callback]
   */
  endStreamChunks(chunks, callback) {
    if (!this.stream) return;
    if (this.isQuic) {
      const inner = this.#inner;
      const writer = this.#getQuicWriter();
      if (!writer || inner.quicWriteEnded) return;
      inner.quicWriteEnded = true;
      if (
        inner.quicWriteQueue.length === 0 &&
        this.#tryQuicWriteSync(writer, chunks)
      ) {
        const res = writer.endSync();
        if (res >= 0) {
          callback?.();
        } else {
          const parser = this;
          PromisePrototypeThen(
            writer.end(),
            function() {
              callback?.();
            },
            function(/** @type {any} */ error) {
              parser.#notifyQuicClose(
                Number(error?.errorCode ?? 0),
                error ? `${error}` : '',
              );
            },
          );
        }
        return;
      }
      ArrayPrototypePush(inner.quicWriteQueue, {
        chunks,
        end: true,
        callback,
      });
      this.blocked = true;
      this.#drainQuicWrites();
      return;
    }

    const dstream = /** @type {Http2Stream | Socket} */ (this.stream);
    if (chunks.length === 0) {
      dstream.end(callback);
      return;
    }
    for (let i = 0; i < chunks.length; i++) {
      if (i !== chunks.length - 1) {
        dstream.write(chunks[i]);
      } else {
        dstream.end(chunks[i], callback);
      }
    }
  }

  /**
   * Closes or destroys the underlying stream.
   * @param {number} code
   */
  closeStream(code) {
    if (!this.stream) return;
    if (this.isQuic) {
      const inner = this.#inner;
      const qstream = /** @type {QuicStreamLike} */ (this.stream);
      if (qstream.destroyed) return;
      if (!inner.quicWriteEnded) {
        this.endStreamChunks([]);
      }
      if (inner.quicCloseTimer === undefined) {
        const graceMs = MathMax(4 * this.smoothedRtt, 1000);
        const timer = setTimeout(function() {
          inner.quicCloseTimer = undefined;
          if (!qstream.destroyed) {
            qstream.destroy();
          }
        }, graceMs);
        timer.unref?.();
        inner.quicCloseTimer = timer;
      }
      return;
    }

    const dstream = /** @type {Http2Stream | Socket} */ (this.stream);
    // @ts-ignore
    if (dstream.close) {
      // @ts-ignore
      dstream.close(code);
      dstream.destroy();
    } else if (dstream.end) {
      dstream.end();
    } else {
      dstream.destroy();
    }
  }

  /**
   * Underlying transport stream ID (CONNECT stream ID), if available.
   * @returns {bigint | null}
   */
  get streamId() {
    if (!this.stream) return null;
    if (this.isQuic) {
      const id = /** @type {any} */ (this.stream).id;
      return typeof id === 'bigint' ? id : null;
    }
    const id = /** @type {any} */ (this.stream).id;
    return typeof id === 'number' ? BigInt(id) : null;
  }

  /**
   * Exports raw TLS keying material from the underlying transport connection (HTTP/2).
   * Matches `TLSSocket.prototype.exportKeyingMaterial(length, label, context)`.
   * @param {number} length
   * @param {string} label
   * @param {Uint8Array} [context]
   * @returns {Uint8Array | undefined}
   */
  exportKeyingMaterial(length, label, context) {
    if (!this.stream) return undefined;
    if (this.isQuic) {
      const conn = /** @type {any} */ (this.stream).session?.connection;
      if (typeof conn?.exportKeyingMaterial !== 'function') return undefined;
      return conn.exportKeyingMaterial(length, label, context);
    }
    const socket = /** @type {any} */ (this.stream).session?.socket;
    if (typeof socket?.exportKeyingMaterial !== 'function') {
      return undefined;
    }
    const exported = socket.exportKeyingMaterial(length, label, context);
    return new Uint8Array(
      exported.buffer,
      exported.byteOffset,
      exported.byteLength,
    );
  }

  /**
   * Smoothed round-trip time estimate in milliseconds.
   * @returns {number}
   */
  get smoothedRtt() {
    if (this.isQuic) {
      const qstream = /** @type {QuicStreamLike} */ (this.stream);
      const rttNs = qstream.session?.stats?.smoothedRtt;
      if (typeof rttNs === 'bigint' && rttNs > 0n) {
        return Number(rttNs / 1_000_000n) || 1;
      }
      return 25;
    }
    // @ts-ignore
    return this.stream.session?.WTrtt || 25;
  }
}

exports.ParserBaseHttp2 = ParserBaseHttp2;
exports.isQuicStream = isQuicStream;
