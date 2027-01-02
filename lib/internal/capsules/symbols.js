'use strict';

// === SHARED CAPSULE CODE ===

const {
  // @ts-ignore
  Symbol,
} = primordials;

const kSetCapsules = Symbol('kSetCapsules');
const kSetStreamId = Symbol('setStreamId');

module.exports = { kSetCapsules, kSetStreamId };
