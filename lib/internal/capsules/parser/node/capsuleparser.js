'use strict';

const {
  // @ts-ignore
  ArrayPrototypePush,
  // @ts-ignore
  MathMin,
  // @ts-ignore
  Number,
  // @ts-ignore
  TypedArrayPrototypeGetByteLength,
  // @ts-ignore
  Uint8Array,
} = primordials;

const {
  codes: {
    ERR_INVALID_STATE,
  },
} = require('internal/errors');

const { ParserBaseHttp2 } = require('internal/capsules/parser/parserbasehttp2');
const {
  lengthVarInt,
  readVarInt,
  writeVarInt,
  advanceBufferToOffset,
  getUint8ArraysfromBuffer,
  advanceBufferBy,
  detachReadBuffers,
} = require('internal/capsules/parser/bufferHelper');

// === SHARED CAPSULE CODE ===

class Http2CapsuleParser extends ParserBaseHttp2 {
  /**
   * @param {import('../parserbasehttp2.js').ParserHttp2Init} stream
   */
  constructor({ stream }) {
    super({
      stream,
    });
    this.mode = 's'; // capsule start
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
    this.remainlength = 0;
  }

  /**
   * @param {Uint8Array[]} data
   */
  parseData(data) {
    if (typeof this.capsSink === 'undefined')
      throw new ERR_INVALID_STATE('No capsParser in writeDatagrams');
    const bufferstate = this.bufferstate;
    ArrayPrototypePush(bufferstate.buffer, ...data);
    bufferstate.size += data.reduce(
      (sum, chunk) => sum + TypedArrayPrototypeGetByteLength(chunk),
      0,
    );

    while (bufferstate.size - bufferstate.offset > 0) {
      switch (this.mode) {
        case 's':
          {
            const capsulestart = bufferstate.offset;
            const capsuleCurBuf = bufferstate.curBuf;
            const capsuleCurBufOffset = bufferstate.curBufOffset;
            const capsuleSize = bufferstate.size;
            // We are at capsule start
            if (bufferstate.size < 2 + bufferstate.offset) {
              bufferstate.offset = capsulestart;
              bufferstate.curBuf = capsuleCurBuf;
              bufferstate.curBufOffset = capsuleCurBufOffset;
              bufferstate.size = capsuleSize;
              detachReadBuffers(bufferstate);
              return;
            }
            const rtype = readVarInt(bufferstate);
            if (
              typeof rtype === 'undefined' ||
              bufferstate.size < 1 + bufferstate.offset
            ) {
              bufferstate.offset = capsulestart;
              bufferstate.curBuf = capsuleCurBuf;
              bufferstate.curBufOffset = capsuleCurBufOffset;
              bufferstate.size = capsuleSize;
              detachReadBuffers(bufferstate);
              return;
            }
            const type = Number(rtype);
            const rlength = readVarInt(bufferstate);
            if (typeof rlength === 'undefined') {
              bufferstate.offset = capsulestart;
              bufferstate.curBuf = capsuleCurBuf;
              bufferstate.curBufOffset = capsuleCurBufOffset;
              bufferstate.size = capsuleSize;
              detachReadBuffers(bufferstate);
              return;
            }
            const length = Number(rlength);
            let checklength = length; // We want to read most times the full capsule
            const offsetend = MathMin(
              bufferstate.offset + length,
              bufferstate.size,
            );
            const offsetbegin = bufferstate.offset;
            if (!this.capsSink.nonfragmentedType(type)) {
              checklength = MathMin(length, 64); // Stream id + some Data
            }
            if (!this.capsSink.checkLengthSanity('Capsule', checklength)) return;
            if (!this.capsSink.checkLengthSanity('Capsule', length)) return;

            if (bufferstate.size < checklength + bufferstate.offset) {
              bufferstate.offset = capsulestart;
              bufferstate.curBuf = capsuleCurBuf;
              bufferstate.curBufOffset = capsuleCurBufOffset;
              bufferstate.size = capsuleSize;
              detachReadBuffers(bufferstate);
              return;
            }
            const capsuleEnd = bufferstate.size >= length + offsetbegin;
            const buffer = getUint8ArraysfromBuffer(
              bufferstate,
              MathMin(bufferstate.size - bufferstate.offset, length),
            );

            this.capsSink.parseCapsule(type, buffer, true, capsuleEnd);
            this.curtype = type;

            if (bufferstate.size < length + offsetbegin) {
              this.remainlength = length + offsetbegin - bufferstate.size;
              this.mode = 'c';
            }
            advanceBufferToOffset(bufferstate, offsetend);
          }
          break;
        case 'c':
          {
            const clength = MathMin(
              bufferstate.size - bufferstate.offset,
              this.remainlength,
            );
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
   * @param {{type: number, headerVints: Array<number>, payload: Uint8Array[]|undefined, end?: () => void}} bs
   * @returns {boolean|undefined}
   */
  writeCapsule({ type, headerVints, payload, end }) {
    let length = 0;
    for (const ind in headerVints) length += lengthVarInt(headerVints[ind]);
    let headlength = length;
    if (payload)
      length += payload.reduce(
        (val, ele) => val + TypedArrayPrototypeGetByteLength(ele),
        0,
      );
    headlength += lengthVarInt(length) + lengthVarInt(type);
    const cdata = new Uint8Array(headlength);
    const bufferstate = {
      offset: 0,
      size: cdata.length,
      buffer: [cdata],
      curBuf: 0,
      curBufOffset: 0,
    };
    writeVarInt(bufferstate, type);
    writeVarInt(bufferstate, length);
    for (const ind in headerVints) writeVarInt(bufferstate, headerVints[ind]);
    if (!this.stream) return;
    const chunks = payload ? [cdata, ...payload] : [cdata];
    if (!end) {
      return this.writeStreamChunks(chunks);
    }
    this.endStreamChunks(chunks, end);
  }

  initialParametersMandatory() {
    // Temporarily set, until support for Settings in node.js is added
    return this.isQuic;
  }
}

exports.Http2CapsuleParser = Http2CapsuleParser;
