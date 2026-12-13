'use strict';

const {
  // @ts-ignore
  BigInt,
  // @ts-ignore
  DateNow,
  // @ts-ignore
  Number,
} = primordials;

let debug = require('internal/util/debuglog').debuglog('capsule', (fn) => {
  debug = fn;
});

// === SHARED CAPSULE CODE ===

/**
 * @typedef {object} FlowControlable
 * @property {(windowOffset: bigint) => void} sendWindowUpdate Sends a window update for the given offset.
 * @property {(windowOffSet: bigint) => void} sendBlocked Signals that the peer is blocked at the given offset.
 * @property {() => boolean} connected Whether the underlying connection is (still) established.
 * @property {(arg: { code: number, reason: string }) => void} closeConnection Closes the connection.
 * @property {() => number} smoothedRtt The smoothed round-trip time estimate.
 */

// Ported from libquiche, QuicStreamIdManager so their license applies to the original in C++
// and the javascript translation
// Copyright (c) 2018 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium  file.
// changes made after the translation are covered by the main license of this package

class FlowController {
  static kSessionFlowControlMultiplier = 1.5;

  /**
   * @param {{tocontrol: FlowControlable
   * sendWindowOffset: bigint,
   * receiveWindowOffset: bigint,
   * shouldAutoTuneReceiveWindow: boolean
   * receiveWindowSizeLimit: bigint,
   * sessionFlowController?: FlowController}} arg
   */

  constructor({
    tocontrol,
    sendWindowOffset,
    receiveWindowOffset,
    receiveWindowSizeLimit,
    shouldAutoTuneReceiveWindow,
    sessionFlowController,
  }) {
    this.tocontrol = tocontrol;
    this.bytesSent = 0n;
    this.sendWindowOffset = BigInt(sendWindowOffset);
    this.bytesConsumed = 0n;
    this.highestReceivedByteOffset = 0n;
    this.receiveWindowOffset = BigInt(receiveWindowOffset);
    this.receiveWindowSize = BigInt(receiveWindowOffset);
    this.receiveWindowSizeLimit = BigInt(receiveWindowSizeLimit);
    this.autoTuneReceiveWindow = shouldAutoTuneReceiveWindow;
    this.sessionFlowController = sessionFlowController;
    this.lastBlockedSendWindowOffset = 0n;
    this.prevWindowUpdateTime = undefined;

    debug(
      'Created flow controller ' +
        ', setting initial receive window offset to: ' +
        this.receiveWindowOffset +
        ', max receive window to: ' +
        this.receiveWindowSize +
        ', max receive window limit to: ' +
        this.receiveWindowSizeLimit +
        ', setting send window offset to: ' +
        this.sendWindowOffset,
    );
  }

  /**
   * @param {number} bytesConsumed
   */
  addBytesConsumed(bytesConsumed) {
    this.bytesConsumed += BigInt(bytesConsumed);
    debug(' consumed ' + bytesConsumed + ' bytes.');

    this.maybeSendWindowUpdate();
  }

  /**
   * @param {number} increaseOffset
   * @returns {boolean}
   */
  updateHighestReceivedOffset(increaseOffset) {
    // Only update if offset has increased.
    /* if (newOffset <= this.highestReceivedByteOffset) {
      return false
    } */

    debug(
      ' highest byte offset increased from ' + this.highestReceivedByteOffset,
      ' to ' + (this.highestReceivedByteOffset + BigInt(increaseOffset)),
    );
    this.highestReceivedByteOffset += BigInt(increaseOffset);
    return true;
  }

  /**
   * @param {bigint} nbytesSent
   */
  addBytesSent(nbytesSent) {
    const bytesSent = nbytesSent;
    if (this.bytesSent + bytesSent > this.sendWindowOffset) {
      debug(
        ' Trying to send an extra ' +
          bytesSent +
          ' bytes, when bytes_sent = ' +
          this.bytesSent +
          ', and send_window_offset_ = ' +
          this.sendWindowOffset,
      );
      this.bytesSent = this.sendWindowOffset;

      // This is an error on our side, close the connection as soon as possible.
      this.tocontrol.closeConnection({
        code: 63, // QUIC_FLOW_CONTROL_SENT_TOO_MUCH_DATA,
        reason:
          this.sendWindowOffset -
          (this.bytesSent + bytesSent) +
          'bytes over send window offset',
      });
      return;
    }
    this.bytesSent += bytesSent;
    debug(' sent ' + bytesSent + ' bytes.');
  }

  flowControlViolation() {
    if (this.highestReceivedByteOffset > this.receiveWindowOffset) {
      debug(
        'Flow control violation on ' +
          ', receive window offset: ' +
          this.receiveWindowOffset +
          ', highest received byte offset: ' +
          this.highestReceivedByteOffset,
      );
      return true;
    }
    return false;
  }

  maybeIncreaseMaxWindowSize() {
    // Core of receive window auto tuning.  This method should be called before a
    // WINDOW_UPDATE frame is sent.  Ideally, window updates should occur close to
    // once per RTT.  If a window update happens much faster than RTT, it implies
    // that the flow control window is imposing a bottleneck.  To prevent this,
    // this method will increase the receive window size (subject to a reasonable
    // upper bound).  For simplicity this algorithm is deliberately asymmetric, in
    // that it may increase window size but never decreases.

    // Keep track of timing between successive window updates.
    const now = DateNow();
    const prev = this.prevWindowUpdateTime;
    this.prevWindowUpdateTime = now;
    if (!prev) {
      debug('first window update for ');
      return;
    }

    if (!this.autoTuneReceiveWindow) {
      return;
    }

    // TODO port need a replacement for this
    // Get outbound RTT.
    const rtt = this.tocontrol.smoothedRtt();
    if (rtt === 0) {
      debug('rtt zero for ');
      return;
    }

    // Now we can compare timing of window updates with RTT.
    const sinceLast = now - prev;
    const twoRtt = 2 * rtt;

    if (sinceLast >= twoRtt) {
      // If interval between window updates is sufficiently large, there
      // is no need to increase receive_window_size_.
      return;
    }
    const oldWindow = this.receiveWindowSize;
    this.increaseWindowSize();

    if (this.receiveWindowSize > oldWindow) {
      debug(
        'New max window increase for ' +
          +' after ' +
          sinceLast +
          ' us, and RTT is ' +
          rtt +
          'us. max wndw: ' +
          this.receiveWindowSize,
      );
      if (this.sessionFlowController !== undefined) {
        this.sessionFlowController.ensureWindowAtLeast(
          BigInt(
            FlowController.kSessionFlowControlMultiplier *
              Number(this.receiveWindowSize),
          ),
        );
      }
    } else {
      // TODO(ckrasic) - add a varz to track this (?).
      debug(
        'Max window at limit for ' +
          ' after ' +
          sinceLast +
          ' us, and RTT is ' +
          rtt +
          'us. Limit size: ' +
          this.receiveWindowSize,
      );
    }
  }

  increaseWindowSize() {
    this.receiveWindowSize *= 2n;
    this.receiveWindowSize =
      this.receiveWindowSize > this.receiveWindowSizeLimit ?
        this.receiveWindowSizeLimit :
        this.receiveWindowSize;
  }

  windowUpdateThreshold() {
    return this.receiveWindowSize / 2n;
  }

  maybeSendWindowUpdate() {
    if (!this.tocontrol.connected()) {
      return;
    }
    // Send WindowUpdate to increase receive window if
    // (receive window offset - consumed bytes) < (max window / 2).
    // This is behaviour copied from SPDY.

    const availableWindow = this.receiveWindowOffset - this.bytesConsumed;
    const threshold = this.windowUpdateThreshold();

    // Treat the initial window as if it is a window update, so if 1/2 the
    // window is used in less than 2 RTTs, the window is increased.
    this.prevWindowUpdateTime ||= DateNow();

    if (availableWindow >= threshold) {
      debug(
        'Not sending WindowUpdate for ' +
          ', available window: ' +
          availableWindow +
          ' >= threshold: ' +
          threshold,
      );
      return;
    }

    this.maybeIncreaseMaxWindowSize();
    this.updateReceiveWindowOffsetAndSendWindowUpdate(availableWindow);
  }

  /**
   * @param {bigint} availableWindow
   */
  updateReceiveWindowOffsetAndSendWindowUpdate(availableWindow) {
    // Update our receive window.
    this.receiveWindowOffset += this.receiveWindowSize - availableWindow;

    debug(
      'Sending WindowUpdate frame for ' +
        ', consumed bytes: ' +
        this.bytesConsumed +
        ', available window: ' +
        availableWindow +
        ', and threshold: ' +
        this.windowUpdateThreshold() +
        ', and receive window size: ' +
        this.receiveWindowSize +
        '. New receive window offset is: ' +
        this.receiveWindowOffset,
    );

    this.sendWindowUpdate();
  }

  maybeSendBlocked() {
    if (
      this.sendWindowSize() !== 0n ||
      this.lastBlockedSendWindowOffset >= this.sendWindowOffset
    ) {
      return;
    }
    debug(
      ' is flow control blocked. ' +
        'Send window: ' +
        this.sendWindowSize() +
        ', bytes sent: ' +
        this.bytesSent +
        ', send limit: ' +
        this.sendWindowOffset,
    );
    // The entire send_window has been consumed, we are now flow control
    // blocked.

    // Keep track of when we last sent a BLOCKED frame so that we only send one
    // at a given send offset.
    this.lastBlockedSendWindowOffset = this.sendWindowOffset;
    this.tocontrol.sendBlocked(this.lastBlockedSendWindowOffset);
  }

  /**
   * @param {bigint} newSendWindowOffset
   * @returns {boolean}
   */
  updateSendWindowOffset(newSendWindowOffset) {
    // Only update if send window has increased.
    if (newSendWindowOffset <= this.sendWindowOffset) {
      return false;
    }

    debug(
      'UpdateSendWindowOffset ' +
        ' with new offset ' +
        newSendWindowOffset +
        ' current offset: ' +
        this.sendWindowOffset +
        ' bytes_sent: ' +
        this.bytesSent,
    );

    // The flow is now unblocked but could have also been unblocked
    // before.  Return true iff this update caused a change from blocked
    // to unblocked.
    const wasPreviouslyBlocked = this.isBlocked();
    this.sendWindowOffset = newSendWindowOffset;
    return wasPreviouslyBlocked;
  }

  /**
   * @param {bigint} windowSize
   */
  ensureWindowAtLeast(windowSize) {
    if (this.receiveWindowSizeLimit >= windowSize) {
      return;
    }

    const availableWindow = this.receiveWindowOffset - this.bytesConsumed;
    this.increaseWindowSize();
    this.updateReceiveWindowOffsetAndSendWindowUpdate(availableWindow);
  }

  isBlocked() {
    return this.sendWindowSize() === 0n;
  }

  sendWindowSize() {
    if (this.bytesSent > this.sendWindowOffset) {
      return 0n;
    }
    return this.sendWindowOffset - this.bytesSent;
  }

  /**
   * @param {bigint} size
   */
  updateReceiveWindowSize(size) {
    debug('UpdateReceiveWindowSize for: ' + size);
    if (this.receiveWindowSize !== this.receiveWindowOffset) {
      debug(
        'receive_window_size_:' +
          this.receiveWindowSize +
          ' != receive_window_offset:' +
          this.receiveWindowOffset,
      );
      return;
    }
    this.receiveWindowSize = size;
    this.receiveWindowOffset = size;
  }

  sendWindowUpdate() {
    this.tocontrol.sendWindowUpdate(this.receiveWindowOffset);
  }
}

exports.FlowController = FlowController;
