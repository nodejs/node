'use strict';

const {
  // @ts-ignore
  BigInt,
  // @ts-ignore
  Number,
  // @ts-ignore
  NumberMAX_SAFE_INTEGER,
  // @ts-ignore
  Set,
  // @ts-ignore
  SetPrototypeAdd,
  // @ts-ignore
  SetPrototypeDelete,
  // @ts-ignore
  SetPrototypeHas,
} = primordials;

const {
  codes: {
    // @ts-ignore
    ERR_INVALID_STATE,
  },
} = require('internal/errors');

let debug = require('internal/util/debuglog').debuglog('capsule', (fn) => {
  debug = fn;
});

// === SHARED CAPSULE CODE ===

/**
 * @typedef {object} StreamIdClient
 * @property {() => boolean} canSendMaxStreams Whether another max streams frame may be sent.
 * @property {(maxStreams: bigint, unidirectional: boolean) => void} sendMaxStreams Sends a max streams frame.
 */

function GetMaxStreamCount() {
  return (0xffffffffn >> 2n) + 1n;
}

// Ported from libquiche, QuicStreamIdManager so their license applies to the original in C++
// and the javascript translation
// Copyright (c) 2018 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium  file.
// changes made after the translation are covered by the main license of this package

class StreamIdManager {
  /**
   * @param {{delegate: StreamIdClient
   * unidirectional: boolean,
   * isclient: boolean,
   * maxAllowedOutgoingStreams: bigint,
   * maxAllowedIncomingStreams: bigint}} arg
   */
  constructor({
    delegate,
    unidirectional,
    isclient,
    maxAllowedOutgoingStreams,
    maxAllowedIncomingStreams,
  }) {
    this.delegate = delegate;
    this.unidirectional = unidirectional;
    this.isclient = isclient;

    this.outgoingMaxStreams = BigInt(maxAllowedOutgoingStreams);

    // The ID to use for the next outgoing stream.
    this.nextOutgoingStreamId = this.getFirstOutgoingStreamId();

    // The number of outgoing streams that have ever been opened, including those
    // that have been closed. This number must never be larger than
    // outgoing_max_streams_.
    this.outgoingStreamCount = 0n;

    // FOR INCOMING STREAMS

    // The actual maximum number of streams that can be opened by the peer.
    this.incomingActualMaxStreams = BigInt(maxAllowedIncomingStreams);
    // Max incoming stream number that has been advertised to the peer and is <=
    // incoming_actual_max_streams_. It is set to incoming_actual_max_streams_
    // when a MAX_STREAMS is sent.
    this.incomingAdvertisedMaxStreams = BigInt(maxAllowedIncomingStreams);

    // Initial maximum on the number of open streams allowed.
    this.incomingInitialMaxOpenStreams = BigInt(maxAllowedIncomingStreams);

    // The number of streams that have been created, including open ones and
    // closed ones.
    this.incomingStreamCount = 0n;

    // Set of stream ids that are less than the largest stream id that has been
    // received, but are nonetheless available to be created.
    this.availableStreams = new Set();

    this.largestPeerCreatedStreamId = BigInt(NumberMAX_SAFE_INTEGER);

    // If true, then the stream limit will never be increased.
    this.stopIncreasingIncomingMaxStreams = false;
  }

  /**
   * @param {bigint} streamCount
   * @returns {{error: string, success?: undefined}|{success: boolean, error?: undefined}}
   */
  onStreamsBlockedFrame(streamCount) {
    if (streamCount > this.incomingAdvertisedMaxStreams) {
      // Peer thinks it can send more streams that we've told it.
      return {
        error:
          "StreamsBlockedFrame's stream count " +
          streamCount +
          ' exceeds incoming max stream ' +
          this.incomingAdvertisedMaxStreams,
      };
    }
    if (this.incomingAdvertisedMaxStreams === this.incomingActualMaxStreams) {
      // We have told peer about current max.
      return { success: true };
    }
    if (
      streamCount < this.incomingActualMaxStreams &&
      this.delegate.canSendMaxStreams()
    ) {
      // Peer thinks it's blocked on a stream count that is less than our current
      // max. Inform the peer of the correct stream count.
      this.sendMaxStreamsFrame();
    }
    return { success: true };
  }

  /**
   * @param {bigint} maxOpenStreams
   * @returns {boolean}
   */
  maybeAllowNewOutgoingStreams(maxOpenStreams) {
    if (maxOpenStreams <= this.outgoingMaxStreams) {
      // Only update the stream count if it would increase the limit.
      return false;
    }

    // This implementation only supports 32 bit Stream IDs, so limit max streams
    // if it would exceed the max 32 bits can express.
    const maxStreamCount = GetMaxStreamCount();
    if (maxOpenStreams < maxStreamCount)
      this.outgoingMaxStreams = maxOpenStreams;
    else this.outgoingMaxStreams = maxStreamCount;

    return true;
  }

  /**
   * @param {bigint} maxOpenStreams
   */
  setMaxOpenIncomingStreams(maxOpenStreams) {
    if (this.incomingStreamCount > 0)
      throw new ERR_INVALID_STATE(
        'non-zero incoming stream count ' +
          this.incomingStreamCount +
          +' when setting max incoming stream to ' +
          maxOpenStreams,
      );
    if (this.incomingInitialMaxOpenStreams !== maxOpenStreams)
      debug(
        this.unidirectional ? 'unidirectional ' : 'bidirectional: ',
        'incoming stream limit changed from ',
        this.incomingInitialMaxOpenStreams,
        ' to ',
        maxOpenStreams,
      );
    this.incomingActualMaxStreams = maxOpenStreams;
    this.incomingAdvertisedMaxStreams = maxOpenStreams;
    this.incomingInitialMaxOpenStreams = maxOpenStreams;
  }

  maybeSendMaxStreamsFrame() {
    const divisor = 2n; // may be modify

    if (divisor > 0n) {
      if (
        this.incomingAdvertisedMaxStreams - this.incomingStreamCount >
        this.incomingInitialMaxOpenStreams / divisor
      ) {
        // Window too large, no advertisement
        return;
      }
    }
    if (
      this.delegate.canSendMaxStreams() &&
      this.incomingAdvertisedMaxStreams < this.incomingActualMaxStreams
    ) {
      this.sendMaxStreamsFrame();
    }
  }

  sendMaxStreamsFrame() {
    if (this.incomingAdvertisedMaxStreams >= this.incomingActualMaxStreams)
      throw new ERR_INVALID_STATE(
        'this.incomingAdvertisedMaxStreams >= this.incomingActualMaxStreams' +
          this.incomingAdvertisedMaxStreams +
          'vs.' +
          this.incomingActualMaxStreams,
      );
    this.incomingAdvertisedMaxStreams = this.incomingActualMaxStreams;
    this.delegate.sendMaxStreams(
      this.incomingAdvertisedMaxStreams,
      this.unidirectional,
    );
  }

  sendMaxStreamsFrameInitial() {
    this.delegate.sendMaxStreams(
      this.incomingAdvertisedMaxStreams,
      this.unidirectional,
    );
  }

  /**
   * @param {bigint} streamId
   */
  onStreamClosed(streamId) {
    // Nothing to do for outgoing streams.
    if (
      (this.isclient && !(streamId & 0x1n)) ||
      (!this.isclient && streamId & 0x1n)
    )
      return;

    // If the stream is inbound, we can increase the actual stream limit and maybe
    // advertise the new limit to the peer.
    if (this.incomingActualMaxStreams === GetMaxStreamCount()) {
      // Reached the maximum stream id value that the implementation
      // supports. Nothing can be done here.
      return;
    }
    if (!this.stopIncreasingIncomingMaxStreams) {
      // One stream closed, and another one can be opened.
      this.incomingActualMaxStreams++;
      this.maybeSendMaxStreamsFrame();
    }
  }

  getNextOutgoingStreamId() {
    if (this.outgoingStreamCount >= this.outgoingMaxStreams)
      throw new ERR_INVALID_STATE(
        'Attempt to allocate a new outgoing stream that would exceed the ' +
          'limit (' +
          +Number(this.outgoingMaxStreams) +
          ')',
      );
    const id = this.nextOutgoingStreamId;
    this.nextOutgoingStreamId += 1n << 2n;
    this.outgoingStreamCount++;
    return id;
  }

  canOpenNextOutgoingStream() {
    return this.outgoingStreamCount < this.outgoingMaxStreams;
  }

  isMaxStreamSet() {
    return this.outgoingMaxStreams > 0n;
  }

  /**
   * @param {bigint} streamId
   * @returns {true|{error: string}}
   */
  maybeIncreaseLargestPeerStreamId(streamId) {
    // |stream_id| must be an incoming stream of the right directionality.

    if (SetPrototypeHas(this.availableStreams, streamId)) {
      SetPrototypeDelete(this.availableStreams, streamId);
      // stream_id is available.
      return true;
    }

    // Calculate increment of incoming_stream_count_ by creating stream_id.
    const delta = 1n << 2n;
    const leastNewStreamId =
      this.largestPeerCreatedStreamId === BigInt(NumberMAX_SAFE_INTEGER) ?
        this.getFirstIncomingStreamId() :
        this.largestPeerCreatedStreamId + delta;
    const streamCountIncrement = (streamId - leastNewStreamId) / delta + 1n;

    if (
      this.incomingStreamCount + streamCountIncrement >
      this.incomingAdvertisedMaxStreams
    ) {
      debug(
        'Failed to create a new incoming stream with id:' +
          streamId +
          ', reaching MAX_STREAMS limit: ' +
          this.incomingAdvertisedMaxStreams +
          '.',
      );
      return {
        error:
          'Stream id ' +
          streamId +
          ' would exceed stream count limit ' +
          this.incomingAdvertisedMaxStreams,
      };
    }

    for (let id = leastNewStreamId; id < streamId; id += delta) {
      SetPrototypeAdd(this.availableStreams, id);
    }
    this.incomingStreamCount += streamCountIncrement;
    this.largestPeerCreatedStreamId = streamId;
    return true;
  }

  /**
   * @param {number} id
   * @returns {boolean}
   */
  isAvailableStream(id) {
    if ((this.isclient && !(id & 0x1)) || (!this.isclient && id & 0x1)) {
      // Stream IDs under next_ougoing_stream_id_ are either open or previously
      // open but now closed.
      return id >= this.nextOutgoingStreamId;
    }
    // For peer created streams, we also need to consider available streams.
    return (
      this.largestPeerCreatedStreamId === BigInt(NumberMAX_SAFE_INTEGER) ||
      id > this.largestPeerCreatedStreamId ||
      SetPrototypeHas(this.availableStreams, id)
    );
  }

  getFirstOutgoingStreamId() {
    let streamid = 0n;
    if (!this.isclient) streamid |= 0x1n;
    if (this.unidirectional) streamid |= 0x2n;
    return streamid;
  }

  getFirstIncomingStreamId() {
    let streamid = 0n;
    if (this.isclient) streamid |= 0x1n;
    if (this.unidirectional) streamid |= 0x2n;
    return streamid;
  }

  get availableIncomingStreams() {
    return this.incomingAdvertisedMaxStreams - this.incomingStreamCount;
  }
}

exports.StreamIdManager = StreamIdManager;
