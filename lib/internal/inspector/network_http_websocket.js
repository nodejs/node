'use strict';

const {
  RegExpPrototypeExec,
  StringPrototypeSlice,
  StringPrototypeStartsWith,
  Uint32Array,
} = primordials;

const { Buffer } = require('buffer');
const { BoundedSlabBuffer } = require('internal/http/websocket_frame_parser');
const { getMonotonicTime } = require('internal/inspector/network');

// Match NetworkAgent::max_resource_buffer_size_ default (5 MiB).
const kMaxBufferedBytes = 5 * 1024 * 1024;
const kInflateChunkSize = 16 * 1024;
const kDeflateTrailer = Buffer.from([0x00, 0x00, 0xff, 0xff]);
const kPermessageDeflateRegExp = /(?:^|,)\s*permessage-deflate(?:\s|;|,|$)/i;
const kServerNoContextTakeoverRegExp = /(?:^|;)\s*server_no_context_takeover(?:\s|;|,|$)/i;
const kClientNoContextTakeoverRegExp = /(?:^|;)\s*client_no_context_takeover(?:\s|;|,|$)/i;

let lazyZlibBinding;
let lazyZlibConstants;
function getZlibInternals() {
  if (lazyZlibBinding === undefined) {
    lazyZlibBinding = internalBinding('zlib');
    lazyZlibConstants = internalBinding('constants').zlib;
  }
  return { binding: lazyZlibBinding, constants: lazyZlibConstants };
}

function noop() {}

// Persistent synchronous raw-inflate wrapper preserving the RFC 7692 LZ77
// sliding window across consecutive permessage-deflate messages.
class SyncRawInflater {
  constructor(maxOutputLength) {
    const { binding, constants } = getZlibInternals();
    this.maxOutputLength = maxOutputLength;
    this.flushFlag = constants.Z_SYNC_FLUSH;
    this.writeState = new Uint32Array(2);
    this.outBuffer = Buffer.allocUnsafe(kInflateChunkSize);
    this.hadError = false;
    this.closed = false;
    this.handle = new binding.Zlib(constants.INFLATERAW);
    this.handle.onerror = () => {
      this.hadError = true;
    };
    this.handle.init(
      constants.Z_DEFAULT_WINDOWBITS,
      constants.Z_DEFAULT_COMPRESSION,
      constants.Z_DEFAULT_MEMLEVEL,
      constants.Z_DEFAULT_STRATEGY,
      this.writeState,
      noop,
      undefined,
      false,
    );
  }

  inflate(payload) {
    if (this.closed) {
      return null;
    }
    this.hadError = false;
    const input = Buffer.concat([payload, kDeflateTrailer], payload.byteLength + 4);
    const output = new BoundedSlabBuffer(this.maxOutputLength);
    let inOff = 0;
    let availInBefore = input.byteLength;

    while (true) {
      this.handle.writeSync(
        this.flushFlag,
        input,
        inOff,
        availInBefore,
        this.outBuffer,
        0,
        this.outBuffer.byteLength,
      );
      if (this.hadError) {
        output.clear();
        return null;
      }

      const availOutAfter = this.writeState[0];
      const availInAfter = this.writeState[1];
      const have = this.outBuffer.byteLength - availOutAfter;

      if (have > 0 && !output.append(this.outBuffer, 0, have)) {
        output.clear();
        return null;
      }

      if (availOutAfter === 0) {
        inOff += availInBefore - availInAfter;
        availInBefore = availInAfter;
      } else {
        break;
      }
    }

    const result = output.toBuffer();
    output.clear();
    return result;
  }

  reset() {
    if (!this.closed) {
      this.hadError = false;
      this.handle.reset();
    }
  }

  close() {
    if (!this.closed) {
      this.closed = true;
      this.handle.close();
      this.handle = null;
      this.outBuffer = null;
    }
  }
}

function toWebSocketUrl(requestUrl) {
  if (StringPrototypeStartsWith(requestUrl, 'https://')) {
    return `wss://${StringPrototypeSlice(requestUrl, 'https://'.length)}`;
  }
  if (StringPrototypeStartsWith(requestUrl, 'http://')) {
    return `ws://${StringPrototypeSlice(requestUrl, 'http://'.length)}`;
  }
  return requestUrl;
}

function createDirectionState(noContextTakeover) {
  return {
    fragments: null,
    inflater: null,
    noContextTakeover,
    inflateCorrupted: false,
    lastSkippedData: 0,
    lastSkippedCompressed: 0,
  };
}

function createWebSocketSessionState(responseHeaders) {
  const extensionsHeader = responseHeaders?.['sec-websocket-extensions'];
  const permessageDeflate = typeof extensionsHeader === 'string' &&
    RegExpPrototypeExec(kPermessageDeflateRegExp, extensionsHeader) !== null;
  const serverNoContextTakeover = permessageDeflate &&
    RegExpPrototypeExec(kServerNoContextTakeoverRegExp, extensionsHeader) !== null;
  const clientNoContextTakeover = permessageDeflate &&
    RegExpPrototypeExec(kClientNoContextTakeoverRegExp, extensionsHeader) !== null;
  return {
    closed: false,
    permessageDeflate,
    sent: createDirectionState(clientNoContextTakeover),
    received: createDirectionState(serverNoContextTakeover),
  };
}

function closeDirectionState(dirState) {
  dirState.fragments?.buffer?.clear();
  dirState.fragments = null;
  if (dirState.inflater !== null) {
    try {
      dirState.inflater.close();
    } catch {
      // Ignore close errors during teardown.
    }
    dirState.inflater = null;
  }
}

function closeWebSocketSessionState(state) {
  if (state === undefined || state.closed) {
    return;
  }
  state.closed = true;
  closeDirectionState(state.sent);
  closeDirectionState(state.received);
}

function inflateWebSocketMessage(dirState, payload) {
  if (dirState.inflateCorrupted) {
    return null;
  }
  if (dirState.inflater === null) {
    dirState.inflater = new SyncRawInflater(kMaxBufferedBytes);
  }
  const output = dirState.inflater.inflate(payload);
  if (output !== null) {
    if (dirState.noContextTakeover) {
      dirState.inflater.reset();
    }
    return output;
  }

  if (dirState.noContextTakeover) {
    try {
      dirState.inflater.reset();
    } catch {
      dirState.inflateCorrupted = true;
    }
  } else {
    dirState.inflateCorrupted = true;
    closeDirectionState({ fragments: null, inflater: dirState.inflater });
    dirState.inflater = null;
  }
  return null;
}

function encodeWebSocketPayload(dirState, opcode, payload, compressed, permessageDeflate) {
  let bytes = payload;
  if (compressed) {
    if (!permessageDeflate) {
      // Unnegotiated RSV1: cannot decode reliably as UTF-8 text.
      return opcode === 0x1 ? null : bytes.toString('base64');
    }
    if (bytes.byteLength > 0) {
      bytes = inflateWebSocketMessage(dirState, bytes);
      if (bytes === null) {
        return null;
      }
    }
  }

  if (opcode === 0x1) {
    return bytes.toString('utf8');
  }
  return bytes.toString('base64');
}

function syncSkippedFrames(dirState, skippedTracker, direction) {
  const dirSkipped = skippedTracker?.[direction];
  if (dirSkipped === undefined) {
    return;
  }

  if (dirSkipped.data !== dirState.lastSkippedData) {
    dirState.lastSkippedData = dirSkipped.data;
    // Any skipped data frame invalidates an in-progress fragmented message so
    // remaining continuations cannot be stitched into a corrupt message.
    if (dirState.fragments !== null) {
      dirState.fragments.buffer?.clear();
      dirState.fragments.buffer = null;
      dirState.fragments.invalidated = true;
    }
  }

  if (dirSkipped.compressed !== dirState.lastSkippedCompressed) {
    dirState.lastSkippedCompressed = dirSkipped.compressed;
    // With context takeover, losing any compressed frame desynchronizes the LZ77 window.
    if (!dirState.noContextTakeover) {
      dirState.inflateCorrupted = true;
    }
  }
}

function dispatchWebSocketFrame(requestId, state, direction, frame, emitFn, skippedTracker = undefined) {
  if (state === undefined || state.closed) {
    return;
  }

  const { opcode, fin, masked, compressed, payload } = frame;

  // Control frames (0x8..0xf) may be interleaved with fragmented data messages.
  if ((opcode & 0x08) !== 0) {
    emitFn({
      requestId,
      timestamp: getMonotonicTime(),
      response: {
        opcode,
        mask: masked,
        payloadData: payload.toString('base64'),
      },
    });
    return;
  }

  const dirState = state[direction];
  syncSkippedFrames(dirState, skippedTracker, direction);

  if (opcode !== 0x0) {
    if (fin) {
      dirState.fragments?.buffer?.clear();
      dirState.fragments = null;
      const payloadData = encodeWebSocketPayload(
        dirState,
        opcode,
        payload,
        compressed,
        state.permessageDeflate,
      );
      if (payloadData === null) {
        return;
      }
      emitFn({
        requestId,
        timestamp: getMonotonicTime(),
        response: {
          opcode,
          mask: masked,
          payloadData,
        },
      });
      return;
    }

    if (payload.byteLength > kMaxBufferedBytes) {
      if (compressed && state.permessageDeflate && !dirState.noContextTakeover) {
        dirState.inflateCorrupted = true;
      }
      dirState.fragments = { invalidated: true, buffer: null };
      return;
    }

    const buffer = new BoundedSlabBuffer(kMaxBufferedBytes);
    buffer.append(payload);
    dirState.fragments = {
      opcode,
      masked,
      compressed,
      buffer,
      invalidated: false,
    };
    return;
  }

  // Continuation frame (opcode === 0x0).
  const fragments = dirState.fragments;
  if (fragments === null) {
    return;
  }

  if (fragments.invalidated || !fragments.buffer.append(payload)) {
    fragments.buffer?.clear();
    fragments.buffer = null;
    fragments.invalidated = true;
    if (fragments.compressed && state.permessageDeflate && !dirState.noContextTakeover) {
      dirState.inflateCorrupted = true;
    }
    if (fin) {
      dirState.fragments = null;
    }
    return;
  }

  if (fin) {
    dirState.fragments = null;
    const combined = fragments.buffer.toBuffer();
    fragments.buffer.clear();
    const payloadData = encodeWebSocketPayload(
      dirState,
      fragments.opcode,
      combined,
      fragments.compressed,
      state.permessageDeflate,
    );
    if (payloadData === null) {
      return;
    }
    emitFn({
      requestId,
      timestamp: getMonotonicTime(),
      response: {
        opcode: fragments.opcode,
        mask: fragments.masked,
        payloadData,
      },
    });
  }
}

module.exports = {
  closeWebSocketSessionState,
  createWebSocketSessionState,
  dispatchWebSocketFrame,
  kMaxBufferedBytes,
  toWebSocketUrl,
};
