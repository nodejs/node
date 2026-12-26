'use strict';

const {
  ArrayPrototypeReduce,
  Number,
  PromisePrototypeThen,
  PromiseResolve,
  SafeMap,
  TypedArrayPrototypeGetByteLength,
  Uint8Array,
} = primordials;

const { TextDecoder } = require('internal/encoding');

let debug = require('internal/util/debuglog').debuglog('capsule', (fn) => {
  debug = fn;
});

const { PriorityScheduler } = require('internal/capsules/quicheport/priorityscheduler');
const { kSetCapsules } = require('internal/capsules/symbols');
const {
  readVarInt,
  getUint8ArraysfromBuffer,
  readUint32,
  getUint8ArrayfromBuffer,
} = require('internal/capsules/parser/bufferHelper');

// === SHARED CAPSULE CODE ===

/**
 * @typedef {import('./parserbase.js').ParserBase} ParserBase
 * @typedef {import('../stream.js').CapsuleWebTransportStream} CapsuleWebTransportStream
 * @typedef {import('../stream.js').CapsuleStreamHandler} CapsuleStreamHandler
 * @typedef {import('../session.js').CapsuleWebTransportSession} CapsuleWebTransportSession
 * @typedef {import('../session.js').CapsParserControlable} CapsParserControlable
 */

/**
 * @callback CapsuleParseFn
 * @param {number} type
 * @param {Uint8Array[]|undefined} buffer
 * @param {boolean} startcapsule
 * @param {boolean} endcapsule
 * @returns {void}
 */

/**
 * @typedef {object} CapsuleSink
 * @property {CapsuleParseFn} parseCapsule Handles a parsed capsule.
 * @property {(type: number) => boolean} nonfragmentedType Returns true if the capsule type is delivered unfragmented.
 * @property {(name: string, length: number|undefined) => boolean} checkLengthSanity Validates a capsule length.
 * @property {(code: number, reason: string) => void} receiveClose Handles an incoming session close capsule.
 * @property {() => void} drainWrites Flushes pending writes.
 */

/**
 * @typedef {object} WebTransportCapsulesInit
 * @property {boolean} isclient Whether this endpoint is the client.
 * @property {CapsuleWebTransportSession} nativesession The native webtransport session.
 * @property {CapsParserControlable} sessionControlable Controls the underlying capsule stream.
 * @property {ParserBase} capsuleParser The capsule parser used to read and write capsules.
 * @property {bigint} initialStreamSendWindowOffsetBidi Initial send window for bidirectional streams.
 * @property {bigint} initialStreamSendWindowOffsetUnidi Initial send window for unidirectional streams.
 * @property {bigint} initialStreamReceiveWindowOffset Initial receive window for streams.
 * @property {boolean} streamShouldAutoTuneReceiveWindow Whether stream receive windows are auto tuned.
 * @property {bigint} streamReceiveWindowSizeLimit Maximum stream receive window size.
 * @property {(options: *) => import('../stream.js').CapsuleWebTransportStream} createStream
 *   factory for CapsuleWebTransportStream, injected to avoid a require cycle
 */

class WebTransportCapsules {
  static PADDING = 0x190b4d38;
  static WT_RESET_STREAM = 0x190b4d39;
  static WT_STOP_SENDING = 0x190b4d3a;
  static WT_STREAM_WOFIN = 0x190b4d3b;
  static WT_STREAM_WFIN = 0x190b4d3c;
  static WT_MAX_DATA = 0x190b4d3d;
  static WT_MAX_STREAM_DATA = 0x190b4d3e;
  static WT_MAX_STREAMS_BIDI = 0x190b4d3f;
  static WT_MAX_STREAMS_UNIDI = 0x190b4d40;
  static WT_DATA_BLOCKED = 0x190b4d41;
  static WT_STREAM_DATA_BLOCKED = 0x190b4d42;
  static WT_STREAMS_BLOCKED_UNIDI = 0x190b4d43;
  static WT_STREAMS_BLOCKED_BIDI = 0x190b4d44;
  static WT_CLOSE_SESSION = 0x2843;
  static WT_DRAIN_SESSION = 0x78ae;
  static DATAGRAM = 0x00;

  #inner = {
    /** @type {CapsuleSink|undefined} */
    capsuleSink: undefined,
  };

  /**
   * @param {WebTransportCapsulesInit} arg
   */
  constructor({
    nativesession,
    sessionControlable,
    capsuleParser,
    isclient,
    initialStreamSendWindowOffsetBidi,
    initialStreamSendWindowOffsetUnidi,
    initialStreamReceiveWindowOffset,
    streamShouldAutoTuneReceiveWindow,
    streamReceiveWindowSizeLimit,
    createStream,
  }) {
    this.session = nativesession;
    nativesession[kSetCapsules](this);
    this.sessionControlable = sessionControlable;
    this.capsuleParser = capsuleParser;
    this.isclient = isclient;
    this.createStream = createStream;

    /** @type {bigint} */
    this.initialStreamSendWindowOffsetUnidi = initialStreamSendWindowOffsetUnidi;
    /** @type {bigint} */
    this.initialStreamSendWindowOffsetBidi = initialStreamSendWindowOffsetBidi;
    /** @type {bigint} */
    this.initialStreamReceiveWindowOffset = initialStreamReceiveWindowOffset;
    /** @type {boolean} */
    this.streamShouldAutoTuneReceiveWindow = streamShouldAutoTuneReceiveWindow;
    /** @type {bigint} */
    this.streamReceiveWindowSizeLimit = streamReceiveWindowSizeLimit;

    /** @type {Map<bigint,CapsuleStreamHandler>} */
    this.wtstreams = new SafeMap();

    this.scheduler = new PriorityScheduler();

    /** @type {boolean} */
    this._awaitingInitialLimits = !!capsuleParser.initialParametersMandatory();
    this._gotMaxData = false;
    this._gotMaxStreamsBi = false;
    this._gotMaxStreamsUni = false;
  }

  #checkInitialLimitsComplete() {
    if (!this._awaitingInitialLimits) return;
    if (this._gotMaxData && this._gotMaxStreamsBi && this._gotMaxStreamsUni) {
      this._awaitingInitialLimits = false;
      this.sessionControlable.notifyReady?.();
    }
  }

  /**
   * @param {CapsuleWebTransportStream} stream
   * @param {bigint} streamid
   * @param {{sendOrder: number,sendGroupId: bigint}} priority
   * @param {boolean} incoming
   * @returns {CapsuleStreamHandler|undefined}
   */
  registerNewStream(stream, streamid, priority, incoming) {
    this.scheduler.Register(streamid, priority);
    this.sessionControlable.receiveNewStream(stream);
    const parsertarget = this.wtstreams.get(streamid);
    if (incoming) parsertarget?.receiveSessionId(null);
    return parsertarget;
  }

  /**
   * @param {bigint} streamid
   * @param {CapsuleStreamHandler} parserTarget
   */
  setParserTarget(streamid, parserTarget) {
    this.wtstreams.set(streamid, parserTarget);
  }

  scheduleDrainWrites() {
    if (this._scheduledDrainWriteCall) return;
    const prom = PromiseResolve();
    this._scheduledDrainWriteCall = prom;
    PromisePrototypeThen(
      prom,
      () => {
        delete this._scheduledDrainWriteCall;
        this.drainWrites();
      },
      (/** @type {Error} */ error) => debug('Error in drainWrites', error),
    );
  }

  drainWrites() {
    if (!this.sessionControlable.blocked) this.sessionControlable.drainWrites();
    while (!this.sessionControlable.blocked) {
      const frontId = this.scheduler.PopFront();
      if (typeof frontId === 'undefined') break;
      const stream = this.wtstreams.get(frontId);
      if (!stream) break;
      stream.drainWrites();
    }
  }

  /**
   *
   * @param {bigint} streamid
   * @returns {boolean}
   */
  shouldYieldStream(streamid) {
    return this.scheduler.ShouldYield(streamid);
  }

  /**
   *
   * @param {bigint} streamid
   */
  scheduleDrainWriteStream(streamid) {
    this.scheduler.Schedule(streamid);
  }

  /**
   *
   * @param {bigint} streamid
   */
  removeStream(streamid) {
    this.scheduler.Unregister(streamid);
    this.wtstreams.delete(streamid);
  }

  /**
   *
   * @param {bigint} streamid
   * @param {{sendOrder: number, sendGroupId: bigint}} arg2
   */
  streamUpdateSendOrderAndGroup(streamid, { sendOrder, sendGroupId }) {
    this.scheduler.UpdateSendGroup(streamid, sendGroupId);
    this.scheduler.UpdateSendOrder(streamid, sendOrder);
  }

  /**
   * @param {bigint|undefined} val
   */
  #onMaxData(val) {
    if (
      typeof val !== 'undefined' &&
      this.sessionControlable.flowController.updateSendWindowOffset(val)
    ) {
      let pending = false;
      this.wtstreams.forEach(
        (
          /** @type {CapsuleStreamHandler} */ stream,
          /** @type {bigint} */ streamid,
        ) => {
          pending = true;
          this.scheduleDrainWriteStream(streamid);
        },
      );
      if (pending) this.drainWrites();
    }
    if (this._awaitingInitialLimits) {
      this._gotMaxData = true;
      this.#checkInitialLimitsComplete();
    }
  }

  /**
   * @param {bigint} streamid
   * @param {bigint} offset
   */
  #onMaxStreamData(streamid, offset) {
    const object = this.wtstreams.get(streamid);
    if (object && typeof offset !== 'undefined') {
      if (object.updateSendWindowOffset(offset)) {
        this.scheduleDrainWriteStream(streamid);
        this.drainWrites();
      }
    }
  }

  /**
   * @param {bigint|undefined} maxOpenStreams
   */
  #onMaxStreamUniDi(maxOpenStreams) {
    if (typeof maxOpenStreams === 'undefined') return;
    this.sessionControlable.streamIdMngrUni.maybeAllowNewOutgoingStreams(
      maxOpenStreams,
    );
    this.sessionControlable.trySendingUnidirectionalStreams();
    if (this._awaitingInitialLimits) {
      this._gotMaxStreamsUni = true;
      this.#checkInitialLimitsComplete();
    }
  }

  /**
   * @param {bigint|undefined} maxOpenStreams
   */
  #onMaxStreamBiDi(maxOpenStreams) {
    if (typeof maxOpenStreams === 'undefined') return;
    this.sessionControlable.streamIdMngrBi.maybeAllowNewOutgoingStreams(
      maxOpenStreams,
    );
    this.sessionControlable.trySendingBidirectionalStreams();
    if (this._awaitingInitialLimits) {
      this._gotMaxStreamsBi = true;
      this.#checkInitialLimitsComplete();
    }
  }

  /**
   * @param {bigint|undefined} val
   */
  #onDataBlocked(val) {
    debug('Session received blocked frame ' + val);
    // this.session.flowController.reportBlocked(val)
  }

  /**
   * @param {bigint} streamid
   * @param {bigint} offset
   */
  #onStreamDataBlocked(streamid, offset) {
    debug('Stream ' + streamid + ' received blocked frame ' + offset);
    // Const object = this.wtstreams.get(streamid)
    // if (object && offset) object.flowController.reportBlocked(offset)
  }

  /**
   * @param {bigint|undefined} maxstreams
   */
  #onStreamsBlockedBidi(maxstreams) {
    if (typeof maxstreams === 'undefined') return;
    const ret =
      this.sessionControlable.streamIdMngrBi.onStreamsBlockedFrame(maxstreams);
    if (ret.error) {
      this.sessionControlable.closeConnection({
        code: 105, // QUIC_STREAMS_BLOCKED_DATA , // probably the right one...
        reason: ret.error,
      });
    }
  }

  /**
   * @param {bigint|undefined} maxstreams
   */
  #onStreamsBlockedUnidi(maxstreams) {
    if (typeof maxstreams === 'undefined') return;
    const ret =
      this.sessionControlable.streamIdMngrUni.onStreamsBlockedFrame(maxstreams);
    if (ret.error) {
      this.sessionControlable.closeConnection({
        code: 105, // QUIC_STREAMS_BLOCKED_DATA , // probably the right one...
        reason: ret.error,
      });
    }
  }

  /**
   * @param {{code:  number, reason: string}} opts
   */
  #onCloseWebTransportSession({ code, reason }) {
    this.sessionControlable.receiveClose({
      code,
      reason,
    });
    this.capsuleParser.closeStream(code); // is this necessary
  }

  #onDrain() {
    this.sessionControlable.receivedGoaway();
  }

  get capsuleSink() {
    const inner = this.#inner;
    if (inner.capsuleSink) return inner.capsuleSink;

    const caps = this;

    /** @type {bigint|undefined} */
    let cstreamid;

    /**
     * @param {number} type
     * @param {Uint8Array[]|undefined} buffer Part of the buffer accessible to the capsule
     * @param {boolean} startcapsule the start of wbufferstate is the start of the capsule
     * @param {boolean} endcapsule if not true, more calls will complete the capsule
     */
    function parseCapsule(type, buffer, startcapsule, endcapsule) {
      let streamid;
      const nsize =
        typeof buffer !== 'undefined' ?
          ArrayPrototypeReduce(
            buffer,
            (/** @type {number} */ length, /** @type {Uint8Array} */ val) =>
              length + TypedArrayPrototypeGetByteLength(val),
            0,
          ) :
          0;
      const wbufferstate =
        typeof buffer !== 'undefined' ?
          {
            buffer,
            size: nsize,
            offset: 0,
            curBuf: 0,
            curBufOffset: 0,
          } :
          undefined;
      if (
        caps._awaitingInitialLimits &&
        startcapsule &&
        type !== WebTransportCapsules.PADDING &&
        type !== WebTransportCapsules.WT_MAX_DATA &&
        type !== WebTransportCapsules.WT_MAX_STREAMS_BIDI &&
        type !== WebTransportCapsules.WT_MAX_STREAMS_UNIDI
      ) {
        caps._awaitingInitialLimits = false;
        caps.sessionControlable.notifyReady?.();
      }
      switch (type) {
        case WebTransportCapsules.PADDING:
          // Only padding do nothing
          break;
        case WebTransportCapsules.WT_RESET_STREAM:
        case WebTransportCapsules.WT_STOP_SENDING:
          {
            if (
              !endcapsule ||
              !startcapsule ||
              typeof wbufferstate === 'undefined'
            )
              return;
            const streamid = readVarInt(wbufferstate);
            if (typeof streamid !== 'undefined') {
              const stream = caps.wtstreams.get(streamid);
              const code = readVarInt(wbufferstate);
              const reliableSize =
                type === WebTransportCapsules.WT_RESET_STREAM ?
                  readVarInt(wbufferstate) :
                  undefined;
              if (stream && typeof code !== 'undefined') {
                stream.onStreamSignal(
                  type === WebTransportCapsules.WT_RESET_STREAM ?
                    'resetStream' :
                    'stopSending',
                  Number(code),
                  reliableSize,
                );
              }
            }
          }
          break;
        case WebTransportCapsules.WT_STREAM_WOFIN:
        case WebTransportCapsules.WT_STREAM_WFIN:
          if (typeof wbufferstate === 'undefined') return;
          if (startcapsule) {
            streamid = readVarInt(wbufferstate);
            cstreamid = streamid;
          } else {
            streamid = cstreamid;
          }
          if (typeof streamid !== 'undefined') {
            let object = caps.wtstreams.get(streamid);
            if (!object) {
              object = caps.#newStream(streamid, {
                sendOrder: 0,
                sendGroupId: 0n,
              });
              if (!object) return; // stream broken
            }
            // TODO submit data
            if (wbufferstate.size - wbufferstate.offset >= 0) {
              const fin =
                endcapsule /* The WS packet might be broken into pieces */ &&
                type === WebTransportCapsules.WT_STREAM_WFIN;
              /*  would mean: wbufferstate.size >= length + offsetbegin */
              if (fin || wbufferstate.size - wbufferstate.offset > 0)
                object.recvData({
                  data:
                    wbufferstate.size - wbufferstate.offset > 0 ?
                      getUint8ArraysfromBuffer(
                        wbufferstate,
                        wbufferstate.size - wbufferstate.offset,
                      ) :
                      undefined,
                  fin,
                });
              if (fin) object.onFin();
            }
            if (endcapsule) {
              cstreamid = undefined;
            }
          }
          break;
        case WebTransportCapsules.WT_MAX_DATA:
          if (
            !endcapsule ||
            !startcapsule ||
            typeof wbufferstate === 'undefined'
          )
            return;
          caps.#onMaxData(readVarInt(wbufferstate));
          break;
        case WebTransportCapsules.WT_MAX_STREAM_DATA:
          {
            if (
              !endcapsule ||
              !startcapsule ||
              typeof wbufferstate === 'undefined'
            )
              return;
            const streamid = readVarInt(wbufferstate);
            const offset = readVarInt(wbufferstate);
            if (
              typeof streamid !== 'undefined' &&
              typeof offset !== 'undefined'
            )
              caps.#onMaxStreamData(streamid, offset);
          }
          break;
        case WebTransportCapsules.WT_MAX_STREAMS_BIDI:
          if (
            !endcapsule ||
            !startcapsule ||
            typeof wbufferstate === 'undefined'
          )
            return;
          caps.#onMaxStreamBiDi(readVarInt(wbufferstate));
          break;
        case WebTransportCapsules.WT_MAX_STREAMS_UNIDI:
          if (
            !endcapsule ||
            !startcapsule ||
            typeof wbufferstate === 'undefined'
          )
            return;
          caps.#onMaxStreamUniDi(readVarInt(wbufferstate));
          break;
        case WebTransportCapsules.WT_DATA_BLOCKED:
          if (
            !endcapsule ||
            !startcapsule ||
            typeof wbufferstate === 'undefined'
          )
            return;
          caps.#onDataBlocked(readVarInt(wbufferstate));
          break;
        case WebTransportCapsules.WT_STREAM_DATA_BLOCKED:
          {
            if (
              !endcapsule ||
              !startcapsule ||
              typeof wbufferstate === 'undefined'
            )
              return;
            const streamid = readVarInt(wbufferstate);
            const offset = readVarInt(wbufferstate);
            if (
              typeof streamid !== 'undefined' &&
              typeof offset !== 'undefined'
            )
              caps.#onStreamDataBlocked(streamid, offset);
          }
          break;
        case WebTransportCapsules.WT_STREAMS_BLOCKED_UNIDI:
          if (
            !endcapsule ||
            !startcapsule ||
            typeof wbufferstate === 'undefined'
          )
            return;
          caps.#onStreamsBlockedUnidi(readVarInt(wbufferstate));
          break;
        case WebTransportCapsules.WT_STREAMS_BLOCKED_BIDI:
          if (
            !endcapsule ||
            !startcapsule ||
            typeof wbufferstate === 'undefined'
          )
            return;
          caps.#onStreamsBlockedBidi(readVarInt(wbufferstate));
          break;
        case WebTransportCapsules.WT_CLOSE_SESSION:
          {
            if (
              !endcapsule ||
              !startcapsule ||
              typeof wbufferstate === 'undefined'
            )
              return;
            const code = readUint32(wbufferstate) || 0;
            const decoder = new TextDecoder();
            const reason =
              wbufferstate.size - wbufferstate.offset > 0 ?
                decoder.decode(
                  getUint8ArrayfromBuffer(
                    wbufferstate,
                    wbufferstate.size - wbufferstate.offset,
                  ),
                ) :
                '';
            caps.#onCloseWebTransportSession({ code, reason });
          }
          break;
        case WebTransportCapsules.WT_DRAIN_SESSION:
          if (!endcapsule || !startcapsule) return;
          caps.#onDrain();
          break;
        case WebTransportCapsules.DATAGRAM:
          if (!endcapsule || !startcapsule) return;
          caps.sessionControlable.receiveDatagram(
            (typeof wbufferstate !== 'undefined' &&
              getUint8ArrayfromBuffer(
                wbufferstate,
                wbufferstate.size - wbufferstate.offset,
              )) ||
              new Uint8Array(0),
          );

          break;
        default:
        // do nothing
      }
    }

    /**
     * @param {number} type
     * @returns {boolean}
     */
    function nonfragmentedType(type) {
      return (
        type === WebTransportCapsules.DATAGRAM ||
        type === WebTransportCapsules.WT_MAX_STREAM_DATA ||
        type === WebTransportCapsules.WT_MAX_DATA ||
        type === WebTransportCapsules.WT_RESET_STREAM ||
        type === WebTransportCapsules.WT_STOP_SENDING ||
        type === WebTransportCapsules.WT_MAX_STREAMS_BIDI ||
        type === WebTransportCapsules.WT_MAX_STREAMS_UNIDI ||
        type === WebTransportCapsules.WT_STREAM_DATA_BLOCKED ||
        type === WebTransportCapsules.WT_DATA_BLOCKED ||
        type === WebTransportCapsules.WT_STREAMS_BLOCKED_BIDI ||
        type === WebTransportCapsules.WT_STREAMS_BLOCKED_UNIDI ||
        type === WebTransportCapsules.WT_DRAIN_SESSION ||
        type === WebTransportCapsules.WT_CLOSE_SESSION
      );
    }

    /**
     * @param {string} name
     * @param {number|undefined} length
     * @returns {boolean}
     */
    function checkLengthSanity(name, length) {
      if (
        typeof length === 'undefined' ||
        length > 4 * Number(caps.sessionControlable.receiveWindowSize)
      ) {
        caps.sessionControlable.closeConnection({
          code: 63, // QUIC_FLOW_CONTROL_SENT_TOO_MUCH_DATA, // probably the right one...
          reason: name + ' length too big :' + length,
        });
        return false;
      }
      return true;
    }

    /**
     *
     * @param {number} code
     * @param {string} reason
     */
    function receiveClose(code, reason) {
      caps.sessionControlable.receiveClose({
        // @ts-ignore
        code,
        reason,
      });
    }

    function drainWrites() {
      caps.drainWrites();
    }

    const capsuleSink = {
      checkLengthSanity,
      drainWrites,
      parseCapsule,
      nonfragmentedType,
      receiveClose,
    };
    inner.capsuleSink = capsuleSink;
    return capsuleSink;
  }

  /**
   * @param {bigint} streamid
   * @param {{sendOrder: number,sendGroupId: bigint}} priority
   * @returns {CapsuleStreamHandler|undefined}
   */
  #newStream(streamid, priority) {
    const incoming = this.isclient ? !!(streamid & 0x1n) : !(streamid & 0x1n);
    const streamIdManager =
      streamid & 0x2n ?
        this.sessionControlable.streamIdMngrUni :
        this.sessionControlable.streamIdMngrBi;
    if (incoming) {
      // Only check incoming streams
      const res = streamIdManager.maybeIncreaseLargestPeerStreamId(streamid);
      if (typeof res === 'object' && 'error' in res) {
        // Ok someone overstayed its welcome
        this.sessionControlable.closeConnection({
          code: 20, // QUIC_STREAM_STREAM_CREATION_ERROR , // probably the right one...
          reason: res.error,
        });

        return undefined;
      }
    }
    const unidirectional = !!(streamid & 0x2n);
    const stream = this.createStream({
      streamid,
      unidirectional,
      incoming,
      sessionControl: this.sessionControlable.streamSessionControl,
      capsuleParser: this.capsuleParser,
      wtCapsules: this,
      budget: Number(
        unidirectional ?
          this.initialStreamSendWindowOffsetUnidi :
          this.initialStreamSendWindowOffsetBidi,
      ),
      sessionFlowController: this.sessionControlable.flowController,
      streamIdManager,
      sendGroupId: priority.sendGroupId,
      sendOrder: priority.sendOrder,
    });
    return this.registerNewStream(stream, streamid, priority, incoming);
  }
}

exports.WebTransportCapsules = WebTransportCapsules;
