'use strict';

const {
  validateDictionary,
  validateFunction,
  validateInteger,
  validateObject,
  validateOneOf,
  validateString,
} = require('internal/validators');
const { WebTransportSessionImpl } = require('internal/webtransport/common/session');
const { WebTransportError } = require('internal/webtransport/common/error');

// === SHARED WEBTRANSPORT COMMON CODE ===

/**
 * Creates a validated WebTransportSession instance.
 * @param {ConstructorParameters<typeof WebTransportSessionImpl>[0]} options
 * @returns {WebTransportSessionImpl}
 */
function createWebTransportSession(options) {
  validateObject(options, 'options');
  if (options.onClientConnected !== undefined) {
    validateFunction(options.onClientConnected, 'options.onClientConnected');
  }
  if (options.control !== undefined) {
    validateObject(options.control, 'options.control');
  }
  if (options.creator !== undefined) {
    validateObject(options.creator, 'options.creator');
  }
  if (options.onSessionSetter !== undefined) {
    validateFunction(options.onSessionSetter, 'options.onSessionSetter');
  }
  if (options.header !== undefined) {
    validateDictionary(options.header, 'options.header');
  }
  if (options.userData !== undefined) {
    validateDictionary(options.userData, 'options.userData');
  }
  if (options.peerAddress !== undefined) {
    validateString(options.peerAddress, 'options.peerAddress');
  }
  if (options.datagramsReadableType !== undefined) {
    validateOneOf(
      options.datagramsReadableType,
      'options.datagramsReadableType',
      ['bytes'],
    );
  }
  if (options.sendBudget !== undefined) {
    validateInteger(options.sendBudget, 'options.sendBudget', 0);
  }
  return new WebTransportSessionImpl(options);
}

module.exports = {
  WebTransportError,
  createWebTransportSession,
};

/**
 * @typedef {import('./lib/error.js').WebTransportErrorSource} WebTransportErrorSource
 * @typedef {import('./lib/error.js').WebTransportErrorOptions} WebTransportErrorOptions
 * @typedef {import('./lib/session.js').WebTransportReliabilityMode} WebTransportReliabilityMode
 * @typedef {import('./lib/session.js').WebTransportCongestionControl} WebTransportCongestionControl
 * @typedef {import('./lib/session.js').WebTransportCloseInfo} WebTransportCloseInfo
 * @typedef {import('./lib/session.js').WebTransportDatagramStats} WebTransportDatagramStats
 * @typedef {import('./lib/session.js').WebTransportConnectionStats} WebTransportConnectionStats
 * @typedef {import('./lib/session.js').WebTransportDatagramsWritable} WebTransportDatagramsWritable
 * @typedef {import('./lib/session.js').WebTransportSendOptions} WebTransportSendOptions
 * @typedef {import('./lib/session.js').WebTransportDatagramDuplexStream} WebTransportDatagramDuplexStream
 * @typedef {import('./lib/session.js').WebTransportBidirectionalStream} WebTransportBidirectionalStream
 * @typedef {import('./lib/session.js').WebTransportSendStreamOptions} WebTransportSendStreamOptions
 * @typedef {import('./lib/session.js').WebTransportSession} WebTransportSession
 * @typedef {import('./lib/stream.js').WebTransportSendStreamStats} WebTransportSendStreamStats
 * @typedef {import('./lib/stream.js').WebTransportSendGroup} WebTransportSendGroup
 * @typedef {import('./lib/stream.js').WebTransportSendStream} WebTransportSendStream
 * @typedef {import('./lib/stream.js').WebTransportReceiveStreamStats} WebTransportReceiveStreamStats
 * @typedef {import('./lib/stream.js').WebTransportReceiveStream} WebTransportReceiveStream
 * @typedef {import('./lib/webtransportbase.js').WebTransportHash} WebTransportHash
 * @typedef {import('./lib/webtransportbase.js').WebTransportOptions} WebTransportOptions
 * @typedef {import('./lib/webtransportbase.js').HttpWebTransportInit} HttpWebTransportInit
 * @typedef {import('./lib/webtransportbase.js').WebTransport} WebTransport
 */
