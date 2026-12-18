// Flags: --expose-internals
'use strict';

const common = require('../common');
const assert = require('assert');
const dc = require('diagnostics_channel');
const { EventEmitter } = require('events');
const zlib = require('zlib');

const {
  BoundedSlabBuffer,
  HttpUpgradePreludeSkipper,
  WebSocketFrameParser,
  kDefaultMaxObservedFrameBytes,
  kMaxPreludeHeaderBytes,
} = require('internal/http/websocket_frame_parser');
const {
  kWebSocketSkippedSeq,
  observeClientWebSocketUpgrade,
  observeServerWebSocketUpgrade,
} = require('internal/http/websocket_observer');
const {
  closeWebSocketSessionState,
  createWebSocketSessionState,
  dispatchWebSocketFrame,
  kMaxBufferedBytes,
  toWebSocketUrl,
} = require('internal/inspector/network_http_websocket');

function encodeFrame(opcode, payload, {
  fin = true,
  masked = false,
  compressed = false,
  mask = Buffer.from([1, 2, 3, 4]),
  force64Bit = false,
} = {}) {
  payload = typeof payload === 'string' ? Buffer.from(payload) : payload;
  const header = [(fin ? 0x80 : 0) | (compressed ? 0x40 : 0) | opcode];
  const len = payload.byteLength;

  if (!force64Bit && len < 126) {
    header.push((masked ? 0x80 : 0) | len);
  } else if (!force64Bit && len < 65536) {
    header.push((masked ? 0x80 : 0) | 126, (len >> 8) & 0xff, len & 0xff);
  } else {
    const ext = Buffer.alloc(8);
    ext.writeUInt32BE(Math.floor(len / 0x100000000), 0);
    ext.writeUInt32BE(len >>> 0, 4);
    header.push((masked ? 0x80 : 0) | 127, ...ext);
  }

  if (!masked) {
    return Buffer.concat([Buffer.from(header), payload]);
  }

  const maskedPayload = Buffer.from(payload);
  for (let i = 0; i < maskedPayload.byteLength; i++) {
    maskedPayload[i] ^= mask[i & 3];
  }
  return Buffer.concat([Buffer.from(header), mask, maskedPayload]);
}

function deflateSyncMessage(text) {
  const raw = zlib.deflateRawSync(
    Buffer.from(text, 'utf8'),
    { finishFlush: zlib.constants.Z_SYNC_FLUSH },
  );
  return raw.subarray(0, raw.byteLength - 4);
}

class FakeStream extends EventEmitter {
  constructor() {
    super();
    this._writableState = { defaultEncoding: 'utf8' };
  }

  push() {
    return true;
  }

  write() {
    return true;
  }

  end() {
    this.writableEnded = true;
    return this;
  }
}

// 1. WebSocketFrameParser: multi-chunk payloads (both <= 64 KiB single buffer
//    and > 64 KiB slab accumulation), 64-bit length frames, and > MAX_SAFE_INTEGER.
{
  const slab = new BoundedSlabBuffer(4);
  assert.strictEqual(slab.append(Buffer.alloc(0)), true);
  assert.strictEqual(slab.append(Buffer.from('12345')), false);
  assert.strictEqual(slab.append(Buffer.from('a')), false);

  const frames = [];
  const parser = new WebSocketFrameParser((frame) => {
    frames.push({
      opcode: frame.opcode,
      masked: frame.masked,
      payloadLength: frame.payloadLength,
      payload: Buffer.from(frame.payload),
    });
  });

  // 1a. Split small masked frame (<= 64 KiB) across header and payload chunks.
  const smallPayload = Buffer.alloc(500, 0x62);
  const smallFrame = encodeFrame(0x1, smallPayload, { masked: true });
  parser.execute(smallFrame.subarray(0, 1));
  parser.execute(smallFrame.subarray(1, 50));
  parser.execute(smallFrame.subarray(50, 200));
  parser.execute(smallFrame.subarray(200));

  // 1b. Split large 64-bit frame (> 64 KiB) across multiple chunks to exercise payloadSlabs.
  const largePayload = Buffer.alloc(70 * 1024, 0x63);
  const largeFrame = encodeFrame(0x2, largePayload, { masked: false, force64Bit: true });
  parser.execute(largeFrame.subarray(0, 20 * 1024));
  parser.execute(largeFrame.subarray(20 * 1024, 55 * 1024));
  parser.execute(largeFrame.subarray(55 * 1024));

  assert.strictEqual(frames.length, 2);
  assert.strictEqual(frames[0].masked, true);
  assert.deepStrictEqual(frames[0].payload, smallPayload);
  assert.strictEqual(frames[1].payloadLength, largePayload.byteLength);
  assert.deepStrictEqual(frames[1].payload, largePayload);

  // 1c. 64-bit payload length with MSB set or exceeding Number.MAX_SAFE_INTEGER fails cleanly.
  const msbSetParser = new WebSocketFrameParser(common.mustNotCall());
  msbSetParser.execute(Buffer.from([
    0x82, 127, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x61,
  ]));
  assert.strictEqual(msbSetParser.failed, true);

  const unsafeLenParser = new WebSocketFrameParser(common.mustNotCall());
  unsafeLenParser.execute(Buffer.from([
    0x82, 127, 0x7f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
  ]));
  assert.strictEqual(unsafeLenParser.failed, true);
}

// 2. HttpUpgradePreludeSkipper: empty chunks, passthrough after done, malformed
//    status lines, colonless header lines, split interim 103, split rejection,
//    split overflow, and idempotent reject().
{
  const outputs = [];
  let accepted = 0;
  const skipper = new HttpUpgradePreludeSkipper({
    onAccepted: () => { accepted++; },
    onRejected: common.mustNotCall(),
  });
  skipper.execute(Buffer.alloc(0), common.mustNotCall());

  const splitInterim =
    'HTTP/1.1 103 Early Hints\r\n' +
    'IgnoredLineWithoutColon\r\n' +
    'Link: </a.js>; rel=preload\r\n\r\n' +
    'HTTP/1.1 101 Switching Protocols\r\n' +
    'Connection: Upgrade\r\n' +
    'Upgrade: websocket\r\n\r\n';
  skipper.execute(Buffer.from(splitInterim.slice(0, 12), 'latin1'), (d) => outputs.push(d));
  skipper.execute(Buffer.from(splitInterim.slice(12, 35), 'latin1'), (d) => outputs.push(d));
  skipper.execute(Buffer.from(splitInterim.slice(35, 85), 'latin1'), (d) => outputs.push(d));
  skipper.execute(Buffer.from(splitInterim.slice(85), 'latin1'), (d) => outputs.push(d));
  skipper.execute(Buffer.from('after-done'), (d) => outputs.push(Buffer.from(d)));
  assert.strictEqual(accepted, 1);
  assert.deepStrictEqual(outputs, [Buffer.from('after-done')]);

  // Empty header block and malformed status line reject cleanly; reject() is idempotent.
  let rejectCount = 0;
  const emptyHeader = new HttpUpgradePreludeSkipper({
    onAccepted: common.mustNotCall(),
    onRejected: () => { rejectCount++; },
  });
  emptyHeader.execute(Buffer.from('\r\n\r\n'), common.mustNotCall());
  const badStatus = new HttpUpgradePreludeSkipper({
    onAccepted: common.mustNotCall(),
    onRejected: () => { rejectCount++; },
  });
  badStatus.execute(Buffer.from('NOT_HTTP\r\n\r\n'), common.mustNotCall());
  badStatus.reject();
  assert.strictEqual(rejectCount, 2);

  // Split 403 rejection across two chunks.
  let splitReject = 0;
  const split403 = new HttpUpgradePreludeSkipper({
    onAccepted: common.mustNotCall(),
    onRejected: () => { splitReject++; },
  });
  split403.execute(Buffer.from('HTTP/1.1 403 '), common.mustNotCall());
  split403.execute(Buffer.from('Forbidden\r\n\r\nbody'), common.mustNotCall());
  assert.strictEqual(splitReject, 1);

  // Split oversized prelude exceeding kMaxPreludeHeaderBytes without terminator.
  let splitOverflow = 0;
  const overflowSkipper = new HttpUpgradePreludeSkipper({
    onAccepted: common.mustNotCall(),
    onRejected: () => { splitOverflow++; },
  });
  overflowSkipper.execute(Buffer.from('HTTP/1.1 101 '), common.mustNotCall());
  overflowSkipper.execute(Buffer.alloc(kMaxPreludeHeaderBytes + 16, 0x61), common.mustNotCall());
  assert.strictEqual(splitOverflow, 1);

  // Single-chunk prelude exceeding maxBufferBytes without terminator.
  let singleOverflow = 0;
  const singleOverflowSkipper = new HttpUpgradePreludeSkipper({
    onAccepted: common.mustNotCall(),
    onRejected: () => { singleOverflow++; },
  });
  singleOverflowSkipper.execute(Buffer.alloc(kMaxPreludeHeaderBytes + 16, 0x61), common.mustNotCall());
  assert.strictEqual(singleOverflow, 1);
}

// 3. WebSocketObserver: early-return guards, ArrayBuffer & invalid chunks,
//    skipped oversized/compressed frame tracking, server inbound overflow,
//    end() calling write() re-entrantly, deferredCleanup during write/end,
//    and per-direction unsubscribe fail().
{
  const socket = new FakeStream();
  // No subscribers: early returns.
  observeClientWebSocketUpgrade({}, { statusCode: 101, headers: { upgrade: 'websocket' } }, socket, Buffer.alloc(0));
  observeServerWebSocketUpgrade({ headers: { upgrade: 'websocket' } }, socket, socket, Buffer.alloc(0));

  const onRecv = common.mustCall((m) => {
    assert.strictEqual(m.payload.toString(), 'ab');
  }, 1);
  const onSent = common.mustNotCall();
  dc.subscribe('websocket.client.frameReceived', onRecv);
  dc.subscribe('websocket.client.frameSent', onSent);

  // Non-101 client response and non-websocket server header early-return.
  observeClientWebSocketUpgrade({}, { statusCode: 200, headers: { upgrade: 'websocket' } }, socket, Buffer.alloc(0));
  observeServerWebSocketUpgrade({ headers: { upgrade: 'h2c' } }, socket, socket, Buffer.alloc(0));

  const clientReq = {};
  const clientRes = { statusCode: 101, headers: { upgrade: 'websocket' } };
  observeClientWebSocketUpgrade(clientReq, clientRes, socket, Buffer.alloc(0));
  // Duplicate observe on same socket is a no-op.
  observeClientWebSocketUpgrade(clientReq, clientRes, socket, Buffer.alloc(0));

  // ArrayBuffer chunk and unsupported object chunk.
  const abFrame = encodeFrame(0x1, 'ab');
  const ab = abFrame.buffer.slice(abFrame.byteOffset, abFrame.byteOffset + abFrame.byteLength);
  socket.push(ab);
  socket.push({ notABuffer: true });

  // Oversized (> 16 MiB) compressed data frame header triggers recordSkippedDataFrame.
  const hugeLen = kDefaultMaxObservedFrameBytes + 16;
  const hugeHeader = Buffer.alloc(10);
  hugeHeader[0] = 0xc1; // FIN + RSV1 (compressed) + opcode 1
  hugeHeader[1] = 127;
  hugeHeader.writeUInt32BE(0, 2);
  hugeHeader.writeUInt32BE(hugeLen, 6);
  socket.push(hugeHeader);
  assert.strictEqual(clientReq[kWebSocketSkippedSeq].received.data, 1);
  assert.strictEqual(clientReq[kWebSocketSkippedSeq].received.compressed, 1);

  // Unsubscribe recv only -> receivedParser.fail(); then unsubscribe sent -> cleanup().
  dc.unsubscribe('websocket.client.frameReceived', onRecv);
  socket.push(encodeFrame(0x1, 'after-unsub-recv'));
  dc.unsubscribe('websocket.client.frameSent', onSent);
  socket.push(encodeFrame(0x1, 'after-unsub-all'));

  // Test end() calling this.write() internally (observingEnd) and write/end
  // triggering synchronous 'close' (deferredCleanup).
  const reentrantFrames = [];
  const onSent2 = (m) => reentrantFrames.push(m.payload.toString());
  dc.subscribe('websocket.client.frameSent', onSent2);

  class ReentrantEndStream extends FakeStream {
    write(chunk) {
      if (this.closeOnWrite) this.emit('close');
      return super.write(chunk);
    }
    end(chunk) {
      if (chunk) this.write(chunk);
      this.writableEnded = true;
      this.emit('close');
      return this;
    }
  }

  const s1 = new ReentrantEndStream();
  const origWrite1 = s1.write;
  observeClientWebSocketUpgrade({}, clientRes, s1, Buffer.alloc(0));
  s1.end(encodeFrame(0x1, 'via-end', { masked: true }));
  assert.deepStrictEqual(reentrantFrames, ['via-end']);
  assert.strictEqual(s1.write, origWrite1);

  const s2 = new ReentrantEndStream();
  s2.closeOnWrite = true;
  const origWrite2 = s2.write;
  observeClientWebSocketUpgrade({}, clientRes, s2, Buffer.alloc(0));
  s2.write(encodeFrame(0x1, 'sync-close', { masked: true }));
  assert.deepStrictEqual(reentrantFrames, ['via-end', 'sync-close']);
  assert.strictEqual(s2.write, origWrite2);
  dc.unsubscribe('websocket.client.frameSent', onSent2);

  // Server inbound > 64 KiB before 101 triggers pending overflow -> receivedParser.fail().
  const srvRecv = common.mustNotCall();
  const srvSent = common.mustNotCall();
  dc.subscribe('websocket.server.frameReceived', srvRecv);
  dc.subscribe('websocket.server.frameSent', srvSent);
  const srvSock = new FakeStream();
  observeServerWebSocketUpgrade(
    { headers: { upgrade: 'websocket' } },
    srvSock,
    srvSock,
    Buffer.alloc(65 * 1024, 0x41),
  );
  // Duplicate observeServerWebSocketUpgrade is a no-op.
  observeServerWebSocketUpgrade({ headers: { upgrade: 'websocket' } }, srvSock, srvSock, Buffer.alloc(0));
  srvSock.write('HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n\r\n');
  srvSock.push(encodeFrame(0x1, 'ignored-after-overflow', { masked: true }));

  // Unsubscribing before server 101 completes cleans up on next write.
  const srvSock2 = new FakeStream();
  const origSrvWrite2 = srvSock2.write;
  observeServerWebSocketUpgrade({ headers: { upgrade: 'websocket' } }, srvSock2, srvSock2, Buffer.alloc(0));
  dc.unsubscribe('websocket.server.frameReceived', srvRecv);
  dc.unsubscribe('websocket.server.frameSent', srvSent);
  srvSock2.write('HTTP/1.1 101 Switching Protocols\r\n');
  assert.strictEqual(srvSock2.write, origSrvWrite2);

  // Client upgrade-only subscriber leaves socket untouched.
  const clientUpgradeOnlySock = new FakeStream();
  const origClientPush = clientUpgradeOnlySock.push;
  const onClientUpgradeOnly = common.mustCall();
  dc.subscribe('http.client.request.upgrade', onClientUpgradeOnly);
  observeClientWebSocketUpgrade(
    {},
    { statusCode: 101, headers: { upgrade: 'websocket' } },
    clientUpgradeOnlySock,
    Buffer.alloc(0),
  );
  assert.strictEqual(clientUpgradeOnlySock.push, origClientPush);
  dc.unsubscribe('http.client.request.upgrade', onClientUpgradeOnly);

  // Oversized skip with null request is ignored safely; closed wrapped methods are no-ops.
  const nullReqSock = new FakeStream();
  const onNullRecv = common.mustNotCall();
  const onNullSent = common.mustNotCall();
  dc.subscribe('websocket.client.frameReceived', onNullRecv);
  dc.subscribe('websocket.client.frameSent', onNullSent);
  observeClientWebSocketUpgrade(
    null,
    { statusCode: 101, headers: { upgrade: 'websocket' } },
    nullReqSock,
    Buffer.alloc(0),
  );
  const savedWrappedPush = nullReqSock.push;
  const savedWrappedWrite = nullReqSock.write;
  const hugeHeaderNull = Buffer.alloc(10);
  hugeHeaderNull[0] = 0x81;
  hugeHeaderNull[1] = 127;
  hugeHeaderNull.writeUInt32BE(0, 2);
  hugeHeaderNull.writeUInt32BE(kDefaultMaxObservedFrameBytes + 16, 6);
  nullReqSock.push(hugeHeaderNull);
  nullReqSock.emit('close');
  // Calling retained references after close must safely no-op observation.
  savedWrappedPush.call(nullReqSock, encodeFrame(0x1, 'post-close'));
  savedWrappedWrite.call(nullReqSock, encodeFrame(0x1, 'post-close', { masked: true }));
  dc.unsubscribe('websocket.client.frameReceived', onNullRecv);
  dc.unsubscribe('websocket.client.frameSent', onNullSent);

  // Server accepts 101 after frameSent unsubscribed while frameReceived remains subscribed.
  const srvRecv3 = common.mustCall((m) => assert.strictEqual(m.payload.toString(), 'in'));
  const srvSent3 = common.mustNotCall();
  dc.subscribe('websocket.server.frameReceived', srvRecv3);
  dc.subscribe('websocket.server.frameSent', srvSent3);
  const srvSock4 = new FakeStream();
  observeServerWebSocketUpgrade(
    { headers: { upgrade: 'websocket' } },
    srvSock4,
    srvSock4,
    encodeFrame(0x1, 'in', { masked: true }),
  );
  dc.unsubscribe('websocket.server.frameSent', srvSent3);
  srvSock4.write(Buffer.concat([
    Buffer.from('HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n\r\n'),
    encodeFrame(0x1, 'ignored-sent'),
  ]));
  srvSock4.emit('close');
  dc.unsubscribe('websocket.server.frameReceived', srvRecv3);

  // Server accepts 101 after frameReceived unsubscribed while frameSent remains subscribed.
  const srvSent2 = common.mustCall((m) => assert.strictEqual(m.payload.toString(), 'ok'));
  const srvRecv2 = common.mustNotCall();
  dc.subscribe('websocket.server.frameReceived', srvRecv2);
  dc.subscribe('websocket.server.frameSent', srvSent2);
  const srvSock3 = new FakeStream();
  observeServerWebSocketUpgrade(
    { headers: { upgrade: 'websocket' } },
    srvSock3,
    srvSock3,
    encodeFrame(0x1, 'pending', { masked: true }),
  );
  dc.unsubscribe('websocket.server.frameReceived', srvRecv2);
  srvSock3.write(Buffer.concat([
    Buffer.from('HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n\r\n'),
    encodeFrame(0x1, 'ok'),
  ]));
  srvSock3.emit('close');
  dc.unsubscribe('websocket.server.frameSent', srvSent2);
}

// 4. network_http_websocket: URL conversion, multi-chunk inflate (> 16 KiB),
//    no_context_takeover reset & corrupt recovery, context-takeover corruption,
//    unnegotiated RSV1, compressed skip, fragment overflows, orphan continuations,
//    and closeWebSocketSessionState idempotency.
{
  assert.strictEqual(toWebSocketUrl('https://example.com/ws'), 'wss://example.com/ws');
  assert.strictEqual(toWebSocketUrl('http://example.com/ws'), 'ws://example.com/ws');
  assert.strictEqual(toWebSocketUrl('ws://already.example/ws'), 'ws://already.example/ws');

  // 4a. server_no_context_takeover: > 16 KiB inflate, corrupt payload recovery, then valid msg.
  const stateNoTakeover = createWebSocketSessionState({
    'sec-websocket-extensions': 'permessage-deflate; server_no_context_takeover',
  });
  const emittedNoTakeover = [];
  const bigText = 'hello-world-'.repeat(3000); // 36 KiB (> 16 KiB inflate chunk)
  dispatchWebSocketFrame('ws-1', stateNoTakeover, 'received', {
    opcode: 1,
    fin: true,
    masked: false,
    compressed: true,
    payload: deflateSyncMessage(bigText),
  }, (ev) => emittedNoTakeover.push(ev.response.payloadData));
  // Corrupt compressed payload resets and omits without breaking the next message.
  dispatchWebSocketFrame('ws-1', stateNoTakeover, 'received', {
    opcode: 1,
    fin: true,
    masked: false,
    compressed: true,
    payload: Buffer.from([0xff, 0xff, 0xff, 0xff]),
  }, (ev) => emittedNoTakeover.push(ev.response.payloadData));
  dispatchWebSocketFrame('ws-1', stateNoTakeover, 'received', {
    opcode: 1,
    fin: true,
    masked: false,
    compressed: true,
    payload: deflateSyncMessage('recovered-after-reset'),
  }, (ev) => emittedNoTakeover.push(ev.response.payloadData));
  assert.deepStrictEqual(emittedNoTakeover, [bigText, 'recovered-after-reset']);
  closeWebSocketSessionState(stateNoTakeover);
  closeWebSocketSessionState(stateNoTakeover); // idempotent
  // Dispatch after close is ignored.
  dispatchWebSocketFrame('ws-1', stateNoTakeover, 'received', {
    opcode: 1, fin: true, masked: false, compressed: false, payload: Buffer.from('late'),
  }, common.mustNotCall());

  // 4b. Context takeover: corrupt payload permanently disables compressed decoding for direction.
  const stateTakeover = createWebSocketSessionState({
    'sec-websocket-extensions': 'permessage-deflate',
  });
  dispatchWebSocketFrame('ws-2', stateTakeover, 'received', {
    opcode: 1, fin: true, masked: false, compressed: true, payload: Buffer.from([0xff, 0xff, 0xff]),
  }, common.mustNotCall());
  dispatchWebSocketFrame('ws-2', stateTakeover, 'received', {
    opcode: 1, fin: true, masked: false, compressed: true, payload: deflateSyncMessage('suppressed'),
  }, common.mustNotCall());

  // Oversized inflate output (> 5 MiB) is rejected safely without emitting.
  const stateBomb = createWebSocketSessionState({
    'sec-websocket-extensions': 'permessage-deflate; server_no_context_takeover',
  });
  const bombCompressed = deflateSyncMessage('a'.repeat(kMaxBufferedBytes + 1024));
  dispatchWebSocketFrame('ws-bomb', stateBomb, 'received', {
    opcode: 1, fin: true, masked: false, compressed: true, payload: bombCompressed,
  }, common.mustNotCall());
  closeWebSocketSessionState(stateBomb);

  // 4c. Skipped compressed frame in context takeover marks direction corrupted.
  const stateSkipComp = createWebSocketSessionState({
    'sec-websocket-extensions': 'permessage-deflate',
  });
  dispatchWebSocketFrame(
    'ws-3',
    stateSkipComp,
    'received',
    { opcode: 1, fin: true, masked: false, compressed: true, payload: deflateSyncMessage('suppressed') },
    common.mustNotCall(),
    { received: { data: 1, compressed: 1 }, sent: { data: 0, compressed: 0 } },
  );

  // 4d. Unnegotiated RSV1: text omitted, binary base64-encoded; orphan continuation ignored;
  //     fragmented oversized start and continuation overflow handled cleanly.
  const statePlain = createWebSocketSessionState({});
  const plainEmitted = [];
  dispatchWebSocketFrame('ws-4', statePlain, 'received', {
    opcode: 1, fin: true, masked: false, compressed: true, payload: Buffer.from('raw'),
  }, (ev) => plainEmitted.push(ev.response));
  dispatchWebSocketFrame('ws-4', statePlain, 'received', {
    opcode: 2, fin: true, masked: false, compressed: true, payload: Buffer.from([1, 2]),
  }, (ev) => plainEmitted.push(ev.response));
  // Orphan continuation without start frame is ignored.
  dispatchWebSocketFrame('ws-4', statePlain, 'received', {
    opcode: 0, fin: true, masked: false, compressed: false, payload: Buffer.from('orphan'),
  }, (ev) => plainEmitted.push(ev.response));
  // Oversized first fragment (> kMaxBufferedBytes) invalidates message.
  dispatchWebSocketFrame('ws-4', stateTakeover, 'sent', {
    opcode: 1, fin: false, masked: true, compressed: true, payload: Buffer.alloc(kMaxBufferedBytes + 1),
  }, common.mustNotCall());
  dispatchWebSocketFrame('ws-4', stateTakeover, 'sent', {
    opcode: 0, fin: true, masked: true, compressed: false, payload: Buffer.from('tail'),
  }, common.mustNotCall());
  // Continuation overflow also invalidates compressed takeover direction.
  const stateFragOverflow = createWebSocketSessionState({
    'sec-websocket-extensions': 'permessage-deflate',
  });
  dispatchWebSocketFrame('ws-5', stateFragOverflow, 'sent', {
    opcode: 1, fin: false, masked: true, compressed: true, payload: Buffer.alloc(1024),
  }, common.mustNotCall());
  dispatchWebSocketFrame('ws-5', stateFragOverflow, 'sent', {
    opcode: 0, fin: true, masked: true, compressed: false, payload: Buffer.alloc(kMaxBufferedBytes),
  }, common.mustNotCall());

  assert.deepStrictEqual(plainEmitted, [
    { opcode: 2, mask: false, payloadData: Buffer.from([1, 2]).toString('base64') },
  ]);
  closeWebSocketSessionState(stateTakeover);
  closeWebSocketSessionState(stateSkipComp);
  closeWebSocketSessionState(statePlain);
  closeWebSocketSessionState(stateFragOverflow);
}
