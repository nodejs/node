'use strict';

const {
  ArrayIsArray,
  Boolean,
  MathMin,
  Number,
  NumberIsSafeInteger,
} = primordials;

const { Buffer } = require('buffer');
const { kEmptyObject } = require('internal/util');

const kWebSocketHeaderValueRegExp = /(?:^|,)\s*websocket\s*(?:,|$)/i;
const kUpgradeTokenRegExp = /(?:^|,)\s*upgrade\s*(?:,|$)/i;
const kStatusLineRegExp = /^HTTP\/1\.[01] (\d{3})(?:\s|$)/i;
const kEmptyBuffer = Buffer.alloc(0);
const kHttpHeaderTerminator = Buffer.from('\r\n\r\n');

const kMaxPreludeHeaderBytes = 64 * 1024;
const kDefaultMaxObservedFrameBytes = 16 * 1024 * 1024;
const kSlabSize = 64 * 1024;

const kStateHeader = 0;
const kStatePayload = 1;
const kStateSkipPayload = 2;

function hasHeaderToken(value, regexp) {
  if (ArrayIsArray(value)) {
    for (let i = 0; i < value.length; i++) {
      if (hasHeaderToken(value[i], regexp)) {
        return true;
      }
    }
    return false;
  }

  return typeof value === 'string' && regexp.test(value);
}

function hasWebSocketHeader(value) {
  return hasHeaderToken(value, kWebSocketHeaderValueRegExp);
}

function unmask(payload, mask) {
  const len = payload.length;
  let i = 0;
  for (; i + 3 < len; i += 4) {
    payload[i] ^= mask[0];
    payload[i + 1] ^= mask[1];
    payload[i + 2] ^= mask[2];
    payload[i + 3] ^= mask[3];
  }
  for (; i < len; i++) {
    payload[i] ^= mask[i & 3];
  }
}

// Accumulates arbitrarily small chunks into fixed-size slabs so per-chunk JS
// object/Buffer overhead stays bounded regardless of read fragmentation.
class BoundedSlabBuffer {
  constructor(maxBytes, slabSize = kSlabSize) {
    this.maxBytes = maxBytes;
    this.slabSize = slabSize;
    this.slabs = [];
    this.currentSlab = null;
    this.currentOffset = 0;
    this.totalBytes = 0;
    this.overflow = false;
  }

  append(chunk, start = 0, end = chunk.byteLength) {
    const len = end - start;
    if (len <= 0 || this.overflow) {
      return !this.overflow;
    }
    if (this.totalBytes + len > this.maxBytes) {
      this.clear();
      this.overflow = true;
      return false;
    }

    let pos = start;
    while (pos < end) {
      if (this.currentSlab === null || this.currentOffset === this.currentSlab.byteLength) {
        const remainingBudget = this.maxBytes - this.totalBytes;
        const allocSize = MathMin(this.slabSize, remainingBudget);
        this.currentSlab = Buffer.allocUnsafe(allocSize);
        this.currentOffset = 0;
        this.slabs.push(this.currentSlab);
      }
      const space = this.currentSlab.byteLength - this.currentOffset;
      const copyLen = MathMin(space, end - pos);
      chunk.copy(this.currentSlab, this.currentOffset, pos, pos + copyLen);
      this.currentOffset += copyLen;
      this.totalBytes += copyLen;
      pos += copyLen;
    }
    return true;
  }

  toBuffer() {
    if (this.totalBytes === 0) {
      return kEmptyBuffer;
    }
    if (this.slabs.length === 1) {
      return this.slabs[0].subarray(0, this.currentOffset);
    }
    const parts = [];
    for (let i = 0; i < this.slabs.length - 1; i++) {
      parts.push(this.slabs[i]);
    }
    parts.push(this.currentSlab.subarray(0, this.currentOffset));
    return Buffer.concat(parts, this.totalBytes);
  }

  clear() {
    this.slabs = [];
    this.currentSlab = null;
    this.currentOffset = 0;
    this.totalBytes = 0;
  }
}

class WebSocketFrameParser {
  constructor(onFrame, maxFrameBytes = kDefaultMaxObservedFrameBytes, onFrameSkipped = undefined) {
    this.onFrame = onFrame;
    this.onFrameSkipped = onFrameSkipped;
    this.maxFrameBytes = maxFrameBytes;
    this.failed = false;
    this.state = kStateHeader;
    this.headerBuf = Buffer.allocUnsafe(14);
    this.headerLen = 0;
    this.frameOpcode = 0;
    this.frameFin = false;
    this.frameMasked = false;
    this.frameCompressed = false;
    this.frameMask = Buffer.allocUnsafe(4);
    this.framePayloadLength = 0;
    this.remainingBytes = 0;
    this.singlePayloadBuf = null;
    this.singlePayloadOffset = 0;
    this.payloadSlabs = null;
  }

  reset() {
    this.state = kStateHeader;
    this.headerLen = 0;
    this.remainingBytes = 0;
    this.singlePayloadBuf = null;
    this.singlePayloadOffset = 0;
    this.payloadSlabs = null;
  }

  fail() {
    this.failed = true;
    this.reset();
  }

  execute(chunk) {
    if (this.failed || chunk.byteLength === 0) {
      return;
    }

    let offset = 0;
    const total = chunk.byteLength;

    while (offset < total && !this.failed) {
      if (this.state === kStateHeader) {
        offset = this.consumeHeader(chunk, offset, total);
      } else if (this.state === kStateSkipPayload) {
        const toSkip = MathMin(this.remainingBytes, total - offset);
        offset += toSkip;
        this.remainingBytes -= toSkip;
        if (this.remainingBytes === 0) {
          this.state = kStateHeader;
          this.headerLen = 0;
        }
      } else {
        offset = this.consumePayload(chunk, offset, total);
      }
    }
  }

  consumeHeader(chunk, offset, total) {
    while (offset < total) {
      let needed = 2;
      if (this.headerLen >= 2) {
        const secondByte = this.headerBuf[1];
        const lenIndicator = secondByte & 0x7f;
        if (lenIndicator === 126) {
          needed += 2;
        } else if (lenIndicator === 127) {
          needed += 8;
        }
        if ((secondByte & 0x80) !== 0) {
          needed += 4;
        }
      }

      if (this.headerLen < needed) {
        const copyLen = MathMin(needed - this.headerLen, total - offset);
        chunk.copy(this.headerBuf, this.headerLen, offset, offset + copyLen);
        this.headerLen += copyLen;
        offset += copyLen;
      }

      if (this.headerLen < 2) {
        return offset;
      }

      const secondByte = this.headerBuf[1];
      const lenIndicator = secondByte & 0x7f;
      const masked = Boolean(secondByte & 0x80);
      let fullHeaderLen = 2;
      if (lenIndicator === 126) fullHeaderLen += 2;
      else if (lenIndicator === 127) fullHeaderLen += 8;
      if (masked) fullHeaderLen += 4;

      if (this.headerLen < fullHeaderLen) {
        continue;
      }

      const firstByte = this.headerBuf[0];
      const opcode = firstByte & 0x0f;
      const fin = Boolean(firstByte & 0x80);
      const compressed = Boolean(firstByte & 0x40);

      let payloadLength = lenIndicator;
      let cursor = 2;
      if (lenIndicator === 126) {
        payloadLength = this.headerBuf.readUInt16BE(cursor);
        cursor += 2;
        // RFC 6455 section 5.2: minimal number of bytes MUST be used.
        if (payloadLength < 126) {
          this.fail();
          return total;
        }
      } else if (lenIndicator === 127) {
        const upper = this.headerBuf.readUInt32BE(cursor);
        const lower = this.headerBuf.readUInt32BE(cursor + 4);
        // RFC 6455 section 5.2: the most significant bit MUST be 0.
        if ((upper & 0x80000000) !== 0) {
          this.fail();
          return total;
        }
        payloadLength = upper * 0x100000000 + lower;
        cursor += 8;
        if (!NumberIsSafeInteger(payloadLength) || payloadLength < 65536) {
          this.fail();
          return total;
        }
      }

      // RFC 6455 section 5.5: control frames MUST NOT be fragmented and
      // MUST have a payload length of 125 bytes or less.
      if ((opcode & 0x08) !== 0 && (!fin || payloadLength > 125)) {
        this.fail();
        return total;
      }

      if (masked) {
        this.headerBuf.copy(this.frameMask, 0, cursor, cursor + 4);
      }

      this.frameOpcode = opcode;
      this.frameFin = fin;
      this.frameMasked = masked;
      this.frameCompressed = compressed;
      this.framePayloadLength = payloadLength;
      this.headerLen = 0;

      if (payloadLength === 0) {
        this.emitFrame(kEmptyBuffer);
        return offset;
      }

      if (payloadLength > this.maxFrameBytes) {
        this.state = kStateSkipPayload;
        this.remainingBytes = payloadLength;
        this.onFrameSkipped?.({
          opcode,
          fin,
          masked,
          compressed,
          payloadLength,
        });
        return offset;
      }

      // Fast path: entire payload is already in the current chunk.
      if (total - offset >= payloadLength) {
        let payload = chunk.subarray(offset, offset + payloadLength);
        offset += payloadLength;
        if (masked) {
          payload = Buffer.from(payload);
          unmask(payload, this.frameMask);
        }
        this.emitFrame(payload);
        return offset;
      }

      this.state = kStatePayload;
      this.remainingBytes = payloadLength;
      if (payloadLength <= kSlabSize) {
        this.singlePayloadBuf = Buffer.allocUnsafe(payloadLength);
        this.singlePayloadOffset = 0;
        this.payloadSlabs = null;
      } else {
        this.singlePayloadBuf = null;
        this.singlePayloadOffset = 0;
        this.payloadSlabs = new BoundedSlabBuffer(payloadLength, kSlabSize);
      }
      return offset;
    }

    return offset;
  }

  consumePayload(chunk, offset, total) {
    const take = MathMin(this.remainingBytes, total - offset);
    if (this.singlePayloadBuf !== null) {
      chunk.copy(this.singlePayloadBuf, this.singlePayloadOffset, offset, offset + take);
      this.singlePayloadOffset += take;
    } else {
      this.payloadSlabs.append(chunk, offset, offset + take);
    }
    offset += take;
    this.remainingBytes -= take;

    if (this.remainingBytes === 0) {
      let payload;
      if (this.singlePayloadBuf !== null) {
        payload = this.singlePayloadBuf;
        this.singlePayloadBuf = null;
        this.singlePayloadOffset = 0;
      } else {
        payload = this.payloadSlabs.toBuffer();
        this.payloadSlabs.clear();
        this.payloadSlabs = null;
      }
      this.state = kStateHeader;
      if (this.frameMasked) {
        unmask(payload, this.frameMask);
      }
      this.emitFrame(payload);
    }

    return offset;
  }

  emitFrame(payload) {
    this.onFrame({
      opcode: this.frameOpcode,
      fin: this.frameFin,
      masked: this.frameMasked,
      compressed: this.frameCompressed,
      payloadLength: this.framePayloadLength,
      payload,
    });
  }
}

function isAcceptedWebSocketHandshakeResponse(headerBlock) {
  const lines = headerBlock.split('\r\n');
  if (lines.length === 0) {
    return { status: 'rejected' };
  }

  const statusMatch = kStatusLineRegExp.exec(lines[0]);
  if (statusMatch === null) {
    return { status: 'rejected' };
  }

  const statusCode = Number(statusMatch[1]);
  if (statusCode === 100 || (statusCode >= 102 && statusCode < 200)) {
    return { status: 'interim' };
  }

  if (statusCode !== 101) {
    return { status: 'rejected' };
  }

  let hasUpgradeWebSocket = false;
  let hasConnectionUpgrade = false;

  for (let i = 1; i < lines.length; i++) {
    const line = lines[i];
    const colon = line.indexOf(':');
    if (colon <= 0) {
      continue;
    }
    const name = line.slice(0, colon).trim().toLowerCase();
    const value = line.slice(colon + 1).trim();
    if (name === 'upgrade' && hasWebSocketHeader(value)) {
      hasUpgradeWebSocket = true;
    } else if (name === 'connection' && hasHeaderToken(value, kUpgradeTokenRegExp)) {
      hasConnectionUpgrade = true;
    }
  }

  return {
    status: hasUpgradeWebSocket && hasConnectionUpgrade ? 'accepted' : 'rejected',
  };
}

class HttpUpgradePreludeSkipper {
  constructor({ onAccepted, onRejected } = kEmptyObject) {
    this.done = false;
    this.rejected = false;
    // Retain at most kMaxPreludeHeaderBytes of header + 4-byte CRLFCRLF delimiter.
    this.maxBufferBytes = kMaxPreludeHeaderBytes + kHttpHeaderTerminator.byteLength;
    this.buffer = null;
    this.bufferLen = 0;
    this.onAccepted = onAccepted;
    this.onRejected = onRejected;
  }

  reset() {
    this.buffer = null;
    this.bufferLen = 0;
  }

  reject() {
    if (this.rejected) {
      return;
    }
    this.rejected = true;
    this.reset();
    this.onRejected?.();
  }

  execute(chunk, callback) {
    if (this.rejected || chunk.byteLength === 0) {
      return;
    }

    if (this.done) {
      callback(chunk);
      return;
    }

    let chunkOffset = 0;
    while (!this.done && !this.rejected && chunkOffset < chunk.byteLength) {
      // Fast path: no buffered bytes yet; inspect chunk directly without copying trailing frames.
      if (this.bufferLen === 0) {
        const remaining = chunk.subarray(chunkOffset);
        const searchLimit = MathMin(remaining.byteLength, this.maxBufferBytes);
        const headerEnd = remaining.subarray(0, searchLimit).indexOf(kHttpHeaderTerminator);
        if (headerEnd === -1) {
          if (remaining.byteLength >= this.maxBufferBytes) {
            this.reject();
            return;
          }
          this.buffer = Buffer.allocUnsafe(this.maxBufferBytes);
          remaining.copy(this.buffer, 0, 0, remaining.byteLength);
          this.bufferLen = remaining.byteLength;
          return;
        }

        if (headerEnd > kMaxPreludeHeaderBytes) {
          this.reject();
          return;
        }

        const headerBlock = remaining.toString('latin1', 0, headerEnd);
        const verdict = isAcceptedWebSocketHandshakeResponse(headerBlock);
        chunkOffset += headerEnd + kHttpHeaderTerminator.byteLength;

        if (verdict.status === 'interim') {
          continue;
        }
        if (verdict.status === 'rejected') {
          this.reject();
          return;
        }

        this.done = true;
        this.reset();
        this.onAccepted?.();
        if (chunkOffset < chunk.byteLength) {
          callback(chunk.subarray(chunkOffset));
        }
        return;
      }

      // Copy only enough bytes into the bounded prelude buffer to locate CRLFCRLF.
      const prevLen = this.bufferLen;
      const space = this.maxBufferBytes - prevLen;
      const toCopy = MathMin(space, chunk.byteLength - chunkOffset);
      chunk.copy(this.buffer, prevLen, chunkOffset, chunkOffset + toCopy);
      this.bufferLen += toCopy;

      const searchStart = prevLen >= 3 ? prevLen - 3 : 0;
      const headerEnd = this.buffer.subarray(0, this.bufferLen)
        .indexOf(kHttpHeaderTerminator, searchStart);

      if (headerEnd === -1) {
        chunkOffset += toCopy;
        if (this.bufferLen >= this.maxBufferBytes) {
          this.reject();
          return;
        }
        return;
      }

      if (headerEnd > kMaxPreludeHeaderBytes) {
        this.reject();
        return;
      }

      const headerBlock = this.buffer.toString('latin1', 0, headerEnd);
      const verdict = isAcceptedWebSocketHandshakeResponse(headerBlock);
      const consumedFromBuffer = headerEnd + kHttpHeaderTerminator.byteLength;
      const consumedFromChunk = consumedFromBuffer - prevLen;
      chunkOffset += consumedFromChunk;

      // Clear buffer; any leftover bytes in the current chunk will be processed directly.
      this.bufferLen = 0;

      if (verdict.status === 'interim') {
        continue;
      }
      if (verdict.status === 'rejected') {
        this.reject();
        return;
      }

      this.done = true;
      this.reset();
      this.onAccepted?.();
      if (chunkOffset < chunk.byteLength) {
        callback(chunk.subarray(chunkOffset));
      }
      return;
    }
  }
}

module.exports = {
  BoundedSlabBuffer,
  HttpUpgradePreludeSkipper,
  WebSocketFrameParser,
  hasWebSocketHeader,
  kDefaultMaxObservedFrameBytes,
  kMaxPreludeHeaderBytes,
};
