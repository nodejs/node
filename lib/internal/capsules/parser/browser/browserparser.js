'use strict';

const {
  // @ts-ignore
  ArrayBuffer,
  // @ts-ignore
  ArrayPrototypePush,
  // @ts-ignore
  ArrayPrototypeReduce,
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

let debug = require('internal/util/debuglog').debuglog('capsule', (fn) => {
  debug = fn;
});

function getConnectionRtt() {
  return 25;
}

const { ParserBase } = require('internal/capsules/parser/parserbase');
const {
  lengthVarInt,
  readVarInt,
  writeVarInt,
  getUint8ArraysfromBuffer,
  advanceBufferToOffset,
  detachReadBuffers,
} = require('internal/capsules/parser/bufferHelper');

// === SHARED CAPSULE CODE ===

/**
 * @typedef {{ ws: WebSocket }} ParserWebsocketInit
 */

class BrowserParser extends ParserBase {
  static WS_CONTINUE = 0x0;
  static WS_TEXT = 0x1;
  static WS_BINARY = 0x2;
  static WS_CLOSE = 0x8;
  static WS_PING = 0x9;
  static WS_PONG = 0xa;
  /**
   * @param {ParserWebsocketInit} opts
   */
  constructor({ ws }) {
    super();
    this.ws = ws;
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
    /** @type {number | undefined} */
    this.rtype = undefined;

    this.closesend = false;

    // @ts-ignore
    this.ws.addEventListener('message', (event) => {
      if (event.data instanceof ArrayBuffer) {
        // binary frame
        this.parseData([new Uint8Array(event.data, 0, event.data.byteLength)]);
      } else {
        // text frame
        debug('Illegal text frame', event.data);
      }
    });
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

    const offsetend = bufferstate.size;

    const rtype = readVarInt(bufferstate);
    if (typeof rtype === 'undefined') return;
    const type = Number(rtype);

    const buffer = getUint8ArraysfromBuffer(
      bufferstate,
      bufferstate.size - bufferstate.offset,
    );
    this.capsSink.parseCapsule(type, buffer, true, true);

    advanceBufferToOffset(bufferstate, offsetend);
    detachReadBuffers(bufferstate);
  }

  /**
   * @param {{type: number, headerVints: Array<number|bigint>, payload: Uint8Array[]|undefined, end?: () => void}} bs
   * @returns {boolean}
   */
  writeCapsule({ type, headerVints, payload, end }) {
    let plength = 0;
    for (const ind in headerVints) plength += lengthVarInt(headerVints[ind]);
    plength += lengthVarInt(type);
    const hlength = plength;
    if (payload)
      plength += payload.reduce(
        (val, ele) => val + TypedArrayPrototypeGetByteLength(ele),
        0,
      );

    const cdata = new Uint8Array(plength);
    const bufferstate = {
      offset: 0,
      size: cdata.length,
      buffer: [cdata],
      curBuf: 0,
      curBufOffset: 0,
    };
    writeVarInt(bufferstate, type);
    for (const ind in headerVints) writeVarInt(bufferstate, headerVints[ind]);
    let curpos = hlength;
    if (payload)
      for (const plchunk of payload) {
        const dest = new Uint8Array(
          cdata.buffer,
          cdata.byteOffset + curpos,
          plchunk.length,
        );
        dest.set(plchunk);
        curpos += plchunk.byteLength;
      }
    this.ws.send(cdata);
    if (end) end();

    /* const blocked = this.ws.bufferedAmount > 1024 * 256
    // do something if blocked
    if (blocked) this.blocked = true
    return blocked */
    return false;
  }

  /**
   * @param {number} code
   */

  closeStream(code) {
    this.ws.close(1000);
  }

  initialParametersMandatory() {
    return true;
  }

  /**
   * Smoothed round-trip time estimate in milliseconds.
   * @returns {number}
   */
  get smoothedRtt() {
    return getConnectionRtt();
  }
}

exports.BrowserParser = BrowserParser;
