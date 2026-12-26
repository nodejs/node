'use strict';
const {
  codes: {
    ERR_METHOD_NOT_IMPLEMENTED,
  },
} = require('internal/errors');

const { TextEncoder } = require('internal/encoding');

const { WebTransportCapsules } = require('internal/capsules/parser/webtransportcapsules');

// === SHARED CAPSULE CODE ===

/**
 *
 * @typedef {import('../stream.js').CapsuleStreamHandler} CapsuleStreamHandler
 * @typedef {import('../session.js').CapsParserControlable} CapsParserControlable
 * @typedef {import('../session.js').CapsuleWebTransportSession} CapsuleWebTransportSession
 * @typedef {import('./webtransportcapsules.js').CapsuleSink} CapsuleSink
 */

class ParserBase {
  constructor(/* options */) {
    /** @type  {CapsuleSink|undefined}  */
    this.capsSink = undefined;
    /** @type {boolean} */
    this.blocked = false;
  }

  /**
   * @param {CapsuleSink} capsuleSink
   */
  setCapsuleSink(capsuleSink) {
    this.capsSink = capsuleSink;
  }

  /**
   * @abstract
   * @param {Uint8Array[]} data
   */

  parseData(data) {
    throw new ERR_METHOD_NOT_IMPLEMENTED('parseData()');
  }

  /**
   * @abstract
   * @param {{type: number, headerVints: Array<number|bigint>, payload: Uint8Array[]|undefined, end?: () => void}} bs
   */

  writeCapsule({ type, headerVints, payload, end }) {
    throw new ERR_METHOD_NOT_IMPLEMENTED('writeCapsule()');
  }

  /**
   * @abstract
   * @returns {boolean}
   */
  initialParametersMandatory() {
    throw new ERR_METHOD_NOT_IMPLEMENTED('initialParametersMandatory()');
  }

  /**
   * @param {{code: number, reason: string}} arg
   */
  sendClose({ code, reason }) {
    const encoder = new TextEncoder();
    const payload = encoder.encode('AAAA' + reason);
    payload[0] = (code >> 24) & 0xff;
    payload[1] = (code >> 16) & 0xff;
    payload[2] = (code >> 8) & 0xff;
    payload[3] = code & 0xff;
    this.writeCapsule({
      type: WebTransportCapsules.WT_CLOSE_SESSION,
      headerVints: [],
      payload: [payload],
      end: () => {
        this.closeStream(code);
      },
    });
  }

  /**
   * @param {number} code
   */

  closeStream(code) {
    throw new ERR_METHOD_NOT_IMPLEMENTED('closeStream()');
  }

  /**
   * Underlying transport stream ID (CONNECT stream ID), if available.
   * @returns {bigint | null}
   */
  get streamId() {
    return null;
  }

  /**
   * Exports raw TLS keying material from the underlying transport connection, if supported.
   * Matches `TLSSocket.prototype.exportKeyingMaterial(length, label, context)`.
   * @param {number} _length
   * @param {string} _label
   * @param {Uint8Array} [_context]
   * @returns {Uint8Array | undefined}
   */
  exportKeyingMaterial(_length, _label, _context) {
    return undefined;
  }

  /**
   * Smoothed round-trip time estimate in milliseconds.
   * @returns {number}
   */
  get smoothedRtt() {
    return 25;
  }
}

exports.ParserBase = ParserBase;
