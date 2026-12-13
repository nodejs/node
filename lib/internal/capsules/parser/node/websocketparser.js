'use strict';

const {
  // @ts-ignore
  ArrayPrototypePush,
  // @ts-ignore
  ArrayPrototypeReduce,
  // @ts-ignore
  BigInt,
  // @ts-ignore
  BigUint64Array,
  // @ts-ignore
  MathFloor,
  // @ts-ignore
  MathMin,
  // @ts-ignore
  Number,
  // @ts-ignore
  NumberMAX_SAFE_INTEGER,
  // @ts-ignore
  NumberParseInt,
  // @ts-ignore
  TypedArrayPrototypeGetByteLength,
  // @ts-ignore
  TypedArrayPrototypeGetByteOffset,
  // @ts-ignore
  Uint8Array,
} = primordials;

const {
  codes: {
    ERR_INVALID_STATE,
  },
} = require('internal/errors');

let debug = require('internal/util/debuglog').debuglog('capsule', (fn) => {
  debug = fn;
});

const { randomBytes } = require('crypto');
const {
  advanceBufferToOffset,
  lengthVarInt,
  readVarInt,
  writeVarInt,
  writeUInt8,
  writeUint16BE,
  writeUint32BE,
  writeBigInt64BE,
  readUInt8,
  advanceBuffer,
  getUint8ArrayfromBuffer,
  getUint8ArraysfromBuffer,
  advanceBufferBy,
  readUInt16BE,
  readString,
  detachReadBuffers,
} = require('internal/capsules/parser/bufferHelper');
const { ParserBaseHttp2 } = require('internal/capsules/parser/parserbasehttp2');

// === SHARED CAPSULE CODE ===

/**
 * @typedef {import('node:http2').Http2Stream} Http2Stream
 */

/**
 * @param {{offset: number, buffer: Uint8Array[], size: number, curBuf: number, curBufOffset: number}} bs
 * @returns {number}
 */
function readByte(bs) {
  const val = readUInt8(bs);
  advanceBuffer(bs);
  return val;
}

/**
 * @param {{offset: number, buffer: Uint8Array[], size: number, curBuf: number, curBufOffset: number}} bs
 * @returns {number}
 */
function readWord(bs) {
  let val = readUInt8(bs);
  advanceBuffer(bs);
  val = (val << 8) | readUInt8(bs);
  advanceBuffer(bs);
  return val;
}

/**
 * @param {{offset: number, buffer: Uint8Array[], size: number, curBuf: number, curBufOffset: number}} bs
 * @param {{offset: number, mask: Uint8Array}} ms
 * @returns {number|undefined}
 */
function readVarIntMasked(bs, ms) {
  let val = readUInt8(bs) ^ ms.mask[ms.offset % 4];
  advanceBuffer(bs);
  ms.offset++;
  const prefix = val >>> 6;
  const intlength = 1 << prefix;

  if (bs.offset + intlength - 1 > bs.size) {
    return undefined;
  }
  val = val & 0x3f;
  for (let i = 0; i < intlength - 1; i++) {
    val = (val << 8) | (readUInt8(bs) ^ ms.mask[ms.offset % 4]);
    advanceBuffer(bs);
    ms.offset++;
  }
  return val;
}

/**
 * @param {{offset: number, buffer: Uint8Array[], size: number, curBuf: number, curBufOffset: number}} bs
 * @returns {bigint}
 */
function readQWord(bs) {
  let val = BigInt(readUInt8(bs));
  advanceBuffer(bs);
  val = (val << 8n) | BigInt(readUInt8(bs));
  advanceBuffer(bs);
  val = (val << 8n) | BigInt(readUInt8(bs));
  advanceBuffer(bs);
  val = (val << 8n) | BigInt(readUInt8(bs));
  advanceBuffer(bs);
  val = (val << 8n) | BigInt(readUInt8(bs));
  advanceBuffer(bs);
  val = (val << 8n) | BigInt(readUInt8(bs));
  advanceBuffer(bs);
  val = (val << 8n) | BigInt(readUInt8(bs));
  advanceBuffer(bs);
  val = (val << 8n) | BigInt(readUInt8(bs));
  advanceBuffer(bs);
  return val;
}

/**
 * @param {{offset: number, mask: Uint8Array}} ms
 * @param {Uint8Array} data
 * @param {number} offset
 * @param {number} length
 */
function applyMask(ms, data, offset, length) {
  // Note offset: includes the byteOffset into the buffer
  if (length > 24) {
    let run = 0;
    // Alignment preamble, inspired from ws bufferutil
    while (
      run < length &&
      (offset + run + TypedArrayPrototypeGetByteOffset(data)) % 8
    ) {
      data[run + offset] ^= ms.mask[(run + ms.offset) % 4];
      run++;
    }
    // construct workmask
    const workmask = new Uint8Array(8);
    workmask[0] = ms.mask[(0 + run + ms.offset) % 4];
    workmask[1] = ms.mask[(1 + run + ms.offset) % 4];
    workmask[2] = ms.mask[(2 + run + ms.offset) % 4];
    workmask[3] = ms.mask[(3 + run + ms.offset) % 4];
    workmask[4] = ms.mask[(4 + run + ms.offset) % 4];
    workmask[5] = ms.mask[(5 + run + ms.offset) % 4];
    workmask[6] = ms.mask[(6 + run + ms.offset) % 4];
    workmask[7] = ms.mask[(7 + run + ms.offset) % 4];
    const data64 = new BigUint64Array(
      data.buffer,
      run + offset + data.byteOffset,
      MathFloor((length - run) / 8),
    );
    const workmask64 = new BigUint64Array(workmask.buffer);
    let run64 = 0;
    while (run + 8 < length) {
      data64[run64] ^= workmask64[0];
      run += 8;
      run64++;
    }
    // alignment end
    while (run < length) {
      data[run + offset] ^= ms.mask[(run + ms.offset) % 4];
      run++;
    }
  } else {
    const workmask = new Uint8Array(4);
    workmask[0] = ms.mask[(0 + ms.offset) % 4];
    workmask[1] = ms.mask[(1 + ms.offset) % 4];
    workmask[2] = ms.mask[(2 + ms.offset) % 4];
    workmask[3] = ms.mask[(3 + ms.offset) % 4];
    for (let run = 0; run < length; run++) {
      data[run + offset] ^= workmask[run % 4];
    }
  }
  ms.offset += length;
}

/**
 * @param {{offset: number, mask: Uint8Array}} ms
 * @param {{offset: number, buffer: Uint8Array[], size: number, curBuf: number, curBufOffset: number}} bs
 * @param {number} length
 */
function applyMaskBuffer(ms, bs, length) {
  let curBufOffset = bs.curBufOffset;
  let curBuf = bs.curBuf;
  let remainLen = length;

  while (remainLen > 0) {
    const buf = bs.buffer[curBuf];
    const curbufsize = MathMin(
      TypedArrayPrototypeGetByteLength(buf) - curBufOffset,
      remainLen,
    );
    applyMask(ms, buf, curBufOffset, curbufsize);
    curBufOffset = 0;
    curBuf++;
    remainLen -= curbufsize;
  }
}

/**
 * @param {{offset: number, buffer: Uint8Array[], size: number, curBuf: number, curBufOffset: number}} bs
 * @returns {Uint8Array}
 */
function readMask(bs) {
  const val = new Uint8Array(4);
  val[0] = readUInt8(bs);
  advanceBuffer(bs);
  val[1] = readUInt8(bs);
  advanceBuffer(bs);
  val[2] = readUInt8(bs);
  advanceBuffer(bs);
  val[3] = readUInt8(bs);
  advanceBuffer(bs);
  return val;
}

class WebSocketParser extends ParserBaseHttp2 {
  static WS_CONTINUE = 0x0;
  static WS_TEXT = 0x1;
  static WS_BINARY = 0x2;
  static WS_CLOSE = 0x8;
  static WS_PING = 0x9;
  static WS_PONG = 0xa;
  /**
   * @param {import('../parserbasehttp2.js').ParserHttp2Init} stream
   */
  constructor({ stream }) {
    super({
      stream,
    });
    this.isclient = false; // Only server is supported
    this.mode = 's'; // frame start
    this.bufferstate = {
      /** @type {number} */
      offset: 0,
      /** @type {number} */
      size: 0,
      /** @type {Uint8Array[]} */
      buffer: [],
      /** @type {number} */
      curBuf: 0,
      /** @type {number} */
      curBufOffset: 0,
    };
    /** @type {boolean|undefined} */
    this.rfin = undefined;

    this.bidirectionalLimitsSet = false;
    this.unidirectionalLimitsSet = false;

    /**
     * @type {Uint8Array[]| undefined}
     */
    this.contframes = undefined;
    this.remainlength = 0;

    /** @type {number|undefined} */
    this.lastopcode = undefined;
  }

  /**
   * @param {Uint8Array[]} data
   */
  parseData(data) {
    if (typeof this.capsSink === 'undefined')
      throw new ERR_INVALID_STATE('No capsParser in writeDatagrams');
    const bufferstate = this.bufferstate;
    ArrayPrototypePush(bufferstate.buffer, ...data);
    bufferstate.size += ArrayPrototypeReduce(
      data,
      (/** @type {number} */ sum, /** @type {Uint8Array} */ chunk) =>
        sum + TypedArrayPrototypeGetByteLength(chunk),
      0,
    );
    while (bufferstate.size - bufferstate.offset > 0) {
      switch (this.mode) {
        case 's':
          {
            const framestart = bufferstate.offset;
            const frameCurBuf = bufferstate.curBuf;
            const frameCurBufOffset = bufferstate.curBufOffset;
            const frameSize = bufferstate.size;
            // We are at frame start
            if (bufferstate.size < 2 + bufferstate.offset) {
              bufferstate.offset = framestart;
              bufferstate.curBuf = frameCurBuf;
              bufferstate.curBufOffset = frameCurBufOffset;
              bufferstate.size = frameSize;
              detachReadBuffers(bufferstate);
              return;
            }
            let curbyte = readByte(bufferstate);
            const wsfin = !!((curbyte & 0x80) >>> 7);
            const rsv = (curbyte & 0x30) >>> 4;
            if (rsv !== 0) {
              debug('Rsv bits set, should not happen!');
            }
            const opcode = curbyte & 0x0f;
            curbyte = readByte(bufferstate);
            const mask = (curbyte & 0x80) >>> 7;
            const mlength = mask ? 4 : 0;
            /** @type {number | undefined} */
            let plength = curbyte & 0x7f;
            if (plength === 126) {
              if (bufferstate.size < 2 + bufferstate.offset) {
                bufferstate.offset = framestart;
                bufferstate.curBuf = frameCurBuf;
                bufferstate.curBufOffset = frameCurBufOffset;
                bufferstate.size = frameSize;
                detachReadBuffers(bufferstate);
                return;
              }
              plength = readWord(bufferstate);
            } else if (plength === 127) {
              if (bufferstate.size < 8 + bufferstate.offset) {
                bufferstate.offset = framestart;
                bufferstate.curBuf = frameCurBuf;
                bufferstate.curBufOffset = frameCurBufOffset;
                bufferstate.size = frameSize;
                detachReadBuffers(bufferstate);
                return;
              }
              const longlength = readQWord(bufferstate);

              if (
                typeof longlength !== 'undefined' &&
                longlength <= BigInt(NumberMAX_SAFE_INTEGER)
              ) {
                plength = Number(longlength);
              } else {
                plength = undefined;
              }
            }
            if (
              !this.capsSink.checkLengthSanity('Frame', plength) ||
              typeof plength === 'undefined'
            )
              return;
            if (bufferstate.size < mlength + bufferstate.offset) {
              bufferstate.offset = framestart;
              bufferstate.curBuf = frameCurBuf;
              bufferstate.curBufOffset = frameCurBufOffset;
              bufferstate.size = frameSize;
              detachReadBuffers(bufferstate);
              return;
            }
            if (mask) {
              this.maskcontext = {
                mask: readMask(bufferstate),
                offset: 0,
              };
            } else {
              this.maskcontext = undefined;
            }
            if (!wsfin && opcode !== WebSocketParser.WS_CONTINUE) {
              this.lastopcode = opcode;
              this.contframes = undefined; // reset
            }
            const lastopcode = this.lastopcode; // local copy
            if (wsfin) this.lastopcode = undefined;
            if (
              opcode === WebSocketParser.WS_CLOSE ||
              opcode === WebSocketParser.WS_PING ||
              opcode === WebSocketParser.WS_PONG
            ) {
              const length = plength;
              if (
                !this.capsSink.checkLengthSanity('Capsule', length) ||
                typeof length === 'undefined'
              )
                return;
              else if (bufferstate.size < length + bufferstate.offset) {
                bufferstate.offset = framestart;
                bufferstate.curBuf = frameCurBuf;
                bufferstate.curBufOffset = frameCurBufOffset;
                bufferstate.size = frameSize;
                this.lastopcode = lastopcode;
                detachReadBuffers(bufferstate);
                return;
              }

              switch (opcode) {
                case WebSocketParser.WS_CLOSE:
                  if (!this.closesend) {
                    if (this.maskcontext)
                      applyMaskBuffer(this.maskcontext, bufferstate, length);
                    this.sendCloseInt(
                      getUint8ArrayfromBuffer(bufferstate, length),
                    );
                    let code = 0;
                    let error = 'Session websocket closed';
                    if (length > 2) {
                      const wbufferstate = { ...bufferstate }; // working copy
                      code = readUInt16BE(wbufferstate);
                      const terror = readString(wbufferstate, length - 2);
                      let tokens = terror.split(':');
                      if (tokens.length > 1) {
                        code = NumberParseInt(tokens[0]);
                        tokens = tokens.slice(1);
                      }
                      error = tokens.join(':');
                    }
                    this.capsSink.receiveClose(code, error);
                  } else {
                    // just the answer
                  }
                  break;
                case WebSocketParser.WS_PING:
                  if (this.maskcontext)
                    applyMaskBuffer(this.maskcontext, bufferstate, length);
                  this.sendPong(
                    getUint8ArrayfromBuffer(bufferstate, length) ||
                      new Uint8Array(),
                  );
                  break;
                default: // aka pong
              }
              advanceBufferBy(bufferstate, length);
            } else if (
              opcode === WebSocketParser.WS_BINARY ||
              (opcode === WebSocketParser.WS_CONTINUE &&
                lastopcode === WebSocketParser.WS_BINARY)
            ) {
              let typelength;
              /** @type {any} */
              let type;
              let continuep;

              if (plength === 0) {
                debug('warning empty data frame');
                // empty frame ?
                advanceBufferBy(bufferstate, plength);
                continue;
              }

              if (opcode === WebSocketParser.WS_BINARY) {
                if (bufferstate.size < 2 + bufferstate.offset) {
                  bufferstate.offset = framestart;
                  bufferstate.curBuf = frameCurBuf;
                  bufferstate.curBufOffset = frameCurBufOffset;
                  bufferstate.size = frameSize;
                  this.lastopcode = lastopcode;
                  detachReadBuffers(bufferstate);
                  return;
                }
                continuep = false;
                typelength = -bufferstate.offset;
                // We are at capsule start
                if (this.maskcontext)
                  type = readVarIntMasked(bufferstate, this.maskcontext);
                else type = readVarInt(bufferstate);
                typelength += bufferstate.offset;
                if (
                  typeof type === 'undefined' ||
                  bufferstate.size < 1 + bufferstate.offset
                ) {
                  bufferstate.offset = framestart;
                  bufferstate.curBuf = frameCurBuf;
                  bufferstate.curBufOffset = frameCurBufOffset;
                  bufferstate.size = frameSize;
                  this.lastopcode = lastopcode;
                  detachReadBuffers(bufferstate);
                  return;
                }
                this.curtype = type;
              } else {
                // For the case of a continuation packet
                continuep = true;
                typelength = 0;
                type = this.curtype;
              }
              const length = plength - typelength;

              let checklength = length; // We want to read most times the full capsule
              const offsetend = MathMin(
                bufferstate.offset + length,
                bufferstate.size,
              );
              const offsetbegin = bufferstate.offset;
              if (!this.capsSink.nonfragmentedType(type)) {
                checklength = MathMin(length, 64); // Stream id + some Data
              }
              if (bufferstate.size < checklength + bufferstate.offset) {
                bufferstate.offset = framestart;
                bufferstate.curBuf = frameCurBuf;
                bufferstate.curBufOffset = frameCurBufOffset;
                bufferstate.size = frameSize;
                this.lastopcode = lastopcode;
                detachReadBuffers(bufferstate);
                return;
              }
              // All safeguards passed now apply the mask
              if (this.maskcontext)
                applyMaskBuffer(
                  this.maskcontext,
                  bufferstate,
                  offsetend - bufferstate.offset,
                );
              let wbufferstate = { ...bufferstate };

              wbufferstate.size = offsetend; // Restrict to capsule area
              if (this.capsSink.nonfragmentedType(type)) {
                if (wsfin) {
                  if (this.contframes) {
                    const newframes = getUint8ArraysfromBuffer(
                      bufferstate,
                      offsetend - bufferstate.offset,
                    );
                    if (newframes)
                      ArrayPrototypePush(this.contframes, ...newframes);
                    // We need to concat all buffers super
                    const nsize = ArrayPrototypeReduce(
                      this.contframes,
                      (
                        /** @type {number} */ length,
                        /** @type {Uint8Array} */ val,
                      ) => length + TypedArrayPrototypeGetByteLength(val),
                      0,
                    );
                    wbufferstate = {
                      offset: 0,
                      size: MathMin(nsize, length),
                      buffer: this.contframes, // Fix me
                      curBuf: 0,
                      curBufOffset: 0,
                    };
                    this.contframes = undefined; // reset
                  }
                } else {
                  this.contframes ||= [];
                  const newframes = getUint8ArraysfromBuffer(
                    bufferstate,
                    offsetend - bufferstate.offset,
                  );
                  if (newframes)
                    ArrayPrototypePush(this.contframes, ...newframes);
                }
              }
              const capsuleEnd =
                bufferstate.size >= length + offsetbegin && wsfin;
              const buffer = getUint8ArraysfromBuffer(
                wbufferstate,
                MathMin(wbufferstate.size - wbufferstate.offset, length),
              );

              this.capsSink.parseCapsule(type, buffer, !continuep, capsuleEnd);

              if (bufferstate.size < length + offsetbegin) {
                this.remainlength = length + offsetbegin - bufferstate.size;
                this.mode = 'c';

                this.rfin = wsfin;
              }
              advanceBufferToOffset(bufferstate, offsetend);
            } else {
              const length = plength;
              if (bufferstate.offset + length > bufferstate.size) {
                this.mode = 'c';
                this.remainlength =
                  bufferstate.offset + length - bufferstate.size;
                advanceBufferToOffset(bufferstate, bufferstate.size);
              } else {
                advanceBufferBy(bufferstate, length);
              }
            }
          }
          break;
        case 'c':
          {
            const clength = MathMin(
              bufferstate.size - bufferstate.offset,
              this.remainlength,
            );

            if (this.maskcontext)
              applyMaskBuffer(this.maskcontext, bufferstate, clength);
            const buffer = getUint8ArraysfromBuffer(bufferstate, clength);

            this.capsSink.parseCapsule(
              this.curtype,
              buffer,
              false,
              !!this.rfin && this.remainlength === clength,
            );

            this.remainlength = this.remainlength - clength;
            advanceBufferBy(bufferstate, clength);
            if (this.remainlength === 0) {
              this.maskcontext = undefined;
              this.mode = 's';
              delete this.rfin;
            }
          }
          break;
      }
    }
    detachReadBuffers(bufferstate);
  }

  /**
   * @param {{code: number, reason: string}} arg
   */
  sendClose({ code, reason }) {
    super.sendClose({ code, reason });
    this.sendCloseInt();
  }

  /**
   * @param {Uint8Array} [payload]
   */
  sendCloseInt(payload) {
    this.writeWSFrame({ opcode: WebSocketParser.WS_CLOSE, payload });
    this.closesend = true;
  }

  /**
   * @param {Uint8Array} payload
   */
  sendPong(payload) {
    this.writeWSFrame({ opcode: WebSocketParser.WS_PONG, payload });
  }

  /**
   * @param {{type: number, headerVints: Array<number|bigint>, payload: Uint8Array[]|undefined, end?: () => void}} bs
   * @returns {boolean|undefined}
   */
  writeCapsule({ type, headerVints, payload, end }) {
    let plength = 0;
    for (const ind in headerVints) plength += lengthVarInt(headerVints[ind]);
    plength += lengthVarInt(type);
    let headlength = plength + 2;
    let mask = 0;
    if (this.isclient) {
      headlength += 4;
      mask = 1;
    }
    if (payload)
      plength += ArrayPrototypeReduce(
        payload,
        (/** @type {number} */ val, /** @type {Uint8Array} */ ele) =>
          val + TypedArrayPrototypeGetByteLength(ele),
        0,
      );
    if (plength > 0xffff) {
      headlength += 8;
    } else if (plength > 125) {
      headlength += 2;
    }

    const cdata = new Uint8Array(headlength);
    const bufferstate = {
      offset: 0,
      size: cdata.length,
      buffer: [cdata],
      curBuf: 0,
      curBufOffset: 0,
    };
    const maskstate = this.writeHeader(bufferstate, {
      opcode: WebSocketParser.WS_BINARY,
      plength,
      mask,
    });
    const beginmask = bufferstate.offset;

    writeVarInt(bufferstate, type);

    for (const ind in headerVints) writeVarInt(bufferstate, headerVints[ind]);
    const endmask = bufferstate.offset;
    if (maskstate) {
      applyMaskBuffer(maskstate, bufferstate, endmask - beginmask);
      if (payload) {
        for (const plchunk of payload) {
          applyMask(maskstate, plchunk, 0, plchunk.byteLength);
        }
      }
    }
    const chunks = payload ? [cdata, ...payload] : [cdata];
    return this.writeStreamChunks(chunks, end);
  }

  /**
   * @param {{offset: number, buffer: Uint8Array[], size: number, curBuf: number, curBufOffset: number}} bs
   * @param {{ opcode: number; plength: number; mask: number; }} args
   * @returns {{offset: number, mask: Uint8Array}|undefined}
   */
  writeHeader(bs, { opcode, plength, mask }) {
    writeUInt8(bs, 0x80 | (opcode & 0x0f));
    advanceBuffer(bs);
    let splength = plength;
    if (plength > 0xffff) {
      splength = 127;
    } else if (plength > 125) {
      splength = 126;
    }

    writeUInt8(bs, (mask && 0x80) | (splength & 0x7f));
    advanceBuffer(bs);
    if (plength > 0xffff) {
      writeBigInt64BE(bs, BigInt(plength));
    } else if (plength > 125) {
      writeUint16BE(bs, plength);
    }
    let maskstate;
    if (mask) {
      maskstate = { offset: 0, mask: randomBytes(4) };
      writeUint32BE(bs, maskstate.mask.readUInt32BE(0));
    }
    return maskstate;
  }

  /**
   * @param {{ opcode: number; payload: Uint8Array|undefined; }} args
   * @returns {boolean}
   */
  writeWSFrame({ opcode, payload }) {
    const plength = payload?.byteLength || 0;
    let headlength = 2;
    let mask = 0;
    if (this.isclient) {
      headlength += 4;
      mask = 1;
    }
    if (plength > 0xffff) {
      headlength += 8;
    } else if (plength > 125) {
      headlength += 2;
    }
    const cdata = new Uint8Array(headlength);
    const bufferstate = {
      offset: 0,
      size: cdata.length,
      buffer: [cdata],
      curBuf: 0,
      curBufOffset: 0,
    };
    const maskstate = this.writeHeader(bufferstate, { opcode, plength, mask });

    if (bufferstate.offset !== headlength)
      throw new ERR_INVALID_STATE('Headlength does not match pos');

    if (maskstate && payload)
      applyMask(maskstate, payload, 0, payload.byteLength);
    const chunks = payload ? [cdata, payload] : [cdata];
    return this.writeStreamChunks(chunks);
  }

  /**
   * @param {number} code
   */
  closeStream(code) {
    if (this.isQuic) {
      this.endStreamChunks([]);
      return;
    }
    const stream = /** @type {Http2Stream | import('node:net').Socket} */ (
      this.stream
    );
    // @ts-ignore
    if (stream.close) {
      stream.setTimeout(1000, function() {
        // @ts-ignore
        stream.close(0x00 /* aka NGHTTP2_NO_ERROR */);
      });
    } else if (stream.end) stream.end();
    else throw new ERR_INVALID_STATE('http2:session has no close method');
  }

  initialParametersMandatory() {
    return true;
  }
}

exports.WebSocketParser = WebSocketParser;
