'use strict';

const {
  emitExperimentalWarning,
} = require('internal/util');
emitExperimentalWarning('capsules');

const {
  supportedVersions,
  SETTINGS_WT_ENABLED,
  SETTINGS_WT_INITIAL_MAX_DATA,
  SETTINGS_WT_INITIAL_MAX_STREAM_DATA_UNI,
  SETTINGS_WT_INITIAL_MAX_STREAM_DATA_BIDI_LOCAL,
  SETTINGS_WT_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE,
  SETTINGS_WT_INITIAL_MAX_STREAMS_UNI,
  SETTINGS_WT_INITIAL_MAX_STREAMS_BIDI,
  SETTINGS_WT_SET,
  setupNodejsParser,
  setupBrowserParser,
  createCapsuleWebtransportSession,
} = require('internal/capsules/index');
const { Http2CapsuleParser } = require('internal/capsules/parser/node/capsuleparser');
const { WebSocketParser } = require('internal/capsules/parser/node/websocketparser');
const { BrowserParser } = require('internal/capsules/parser/browser/browserparser');

setupNodejsParser({
  Http2CapsuleParser,
  WebSocketParser,
});
setupBrowserParser({ BrowserParser });

module.exports = {
  supportedVersions,
  SETTINGS_WT_ENABLED,
  SETTINGS_WT_INITIAL_MAX_DATA,
  SETTINGS_WT_INITIAL_MAX_STREAM_DATA_UNI,
  SETTINGS_WT_INITIAL_MAX_STREAM_DATA_BIDI_LOCAL,
  SETTINGS_WT_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE,
  SETTINGS_WT_INITIAL_MAX_STREAMS_UNI,
  SETTINGS_WT_INITIAL_MAX_STREAMS_BIDI,
  SETTINGS_WT_SET,
  createCapsuleWebtransportSession,
};
