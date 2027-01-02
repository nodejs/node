// Flags: --expose-internals
'use strict';

const common = require('../common');
const assert = require('assert');
const dc = require('diagnostics_channel');
const { EventEmitter } = require('events');

const {
  BoundedSlabBuffer,
  HttpUpgradePreludeSkipper,
  WebSocketFrameParser,
  hasWebSocketHeader,
  kMaxPreludeHeaderBytes,
} = require('internal/http/websocket_frame_parser');
const {
  kWebSocketSkippedSeq,
  observeClientWebSocketUpgrade,
  observeServerWebSocketUpgrade,
} = require('internal/http/websocket_observer');
const {
  createWebSocketSessionState,
  dispatchWebSocketFrame,
} = require('internal/inspector/network_http_websocket');

function encodeFrame(opcode, payload, {
  fin = true,
  masked = false,
  mask = Buffer.from([1, 2, 3, 4]),
} = {}) {
  payload = typeof payload === 'string' ? Buffer.from(payload) : payload;

  const header = [
    (fin ? 0x80 : 0) | opcode,
  ];

  const len = payload.byteLength;
  if (len < 126) {
    header.push((masked ? 0x80 : 0) | len);
  } else if (len < 65536) {
    header.push((masked ? 0x80 : 0) | 126, (len >> 8) & 0xff, len & 0xff);
  } else {
    throw new Error('payload too large for test');
  }

  if (!masked) {
    return Buffer.concat([Buffer.from(header), payload]);
  }

  const maskedPayload = Buffer.from(payload);
  for (let i = 0; i < maskedPayload.byteLength; i++) {
    maskedPayload[i] ^= mask[i % 4];
  }

  return Buffer.concat([Buffer.from(header), mask, maskedPayload]);
}

class FakeDuplex extends EventEmitter {
  constructor() {
    super();
    this.writtenChunks = [];
    this._writableState = { defaultEncoding: 'utf8' };
  }

  setDefaultEncoding(encoding) {
    this._writableState.defaultEncoding = encoding;
    return this;
  }

  push(chunk) {
    this.lastPushedChunk = chunk;
    return true;
  }

  write(chunk) {
    this.writtenChunks.push(chunk);
    this.lastWrittenChunk = chunk;
    return true;
  }

  end(chunk) {
    if (chunk !== undefined && typeof chunk !== 'function') {
      this.writtenChunks.push(chunk);
    }
    this.writableEnded = true;
    this.lastEndedChunk = chunk;
    return this;
  }
}

assert.strictEqual(hasWebSocketHeader('websocket'), true);
assert.strictEqual(hasWebSocketHeader('Upgrade, websocket'), true);
assert.strictEqual(hasWebSocketHeader(['keep-alive', 'WebSocket']), true);
assert.strictEqual(hasWebSocketHeader(undefined), false);
assert.strictEqual(hasWebSocketHeader('upgrade'), false);
assert.strictEqual(hasWebSocketHeader(['keep-alive', 'close']), false);

// 1. Parser: oversized frames are skipped without breaking subsequent frames,
//    and invalid control frames (fragmented or payload > 125) fail cleanly.
{
  const frames = [];
  const parser = new WebSocketFrameParser((frame) => {
    frames.push({ opcode: frame.opcode, payload: Buffer.from(frame.payload) });
  }, 16);

  const oversized = encodeFrame(0x1, 'x'.repeat(24));
  const small = encodeFrame(0x1, 'ok');
  parser.execute(oversized.subarray(0, 10));
  parser.execute(Buffer.concat([oversized.subarray(10), small]));
  assert.deepStrictEqual(frames, [{ opcode: 0x1, payload: Buffer.from('ok') }]);

  // Fragmented ping control frame is invalid per RFC 6455 section 5.5.
  parser.execute(encodeFrame(0x9, 'p', { fin: false }));
  assert.strictEqual(parser.failed, true);
  parser.execute(encodeFrame(0x1, 'ignored-after-fail'));
  assert.strictEqual(frames.length, 1);

  // Control frame with payload length 126 is also invalid per RFC 6455 section 5.5.
  const parser2 = new WebSocketFrameParser(common.mustNotCall());
  parser2.execute(encodeFrame(0x8, Buffer.alloc(126)));
  assert.strictEqual(parser2.failed, true);

  // Non-minimal length encodings MUST fail per RFC 6455 section 5.2.
  const nonMinimal16 = Buffer.from([0x81, 126, 0x00, 0x01, 0x61]);
  const parser3 = new WebSocketFrameParser(common.mustNotCall());
  parser3.execute(nonMinimal16);
  assert.strictEqual(parser3.failed, true);

  const nonMinimal64 = Buffer.from([
    0x81, 127, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x64,
  ]);
  const parser4 = new WebSocketFrameParser(common.mustNotCall());
  parser4.execute(nonMinimal64);
  assert.strictEqual(parser4.failed, true);

  // Slab accumulation bounds allocations even for 1-byte reads.
  const slab = new BoundedSlabBuffer(128 * 1024);
  const oneByte = Buffer.from([0x41]);
  for (let i = 0; i < 128 * 1024; i++) {
    assert.strictEqual(slab.append(oneByte), true);
  }
  assert.ok(slab.slabs.length <= 2);
  assert.strictEqual(slab.toBuffer().byteLength, 128 * 1024);

  // Skipping an oversized continuation frame invalidates the in-progress
  // inspector message instead of stitching fragments A and C together.
  const skippedTracker = {
    sent: { data: 0, compressed: 0 },
    received: { data: 0, compressed: 0 },
  };
  const wsState = createWebSocketSessionState({});
  const cdpMessages = [];
  const parser5 = new WebSocketFrameParser(
    (frame) => {
      dispatchWebSocketFrame(
        'req-skip',
        wsState,
        'received',
        frame,
        (ev) => cdpMessages.push(ev.response),
        skippedTracker,
      );
    },
    8,
    (skipped) => {
      if ((skipped.opcode & 0x08) === 0) {
        skippedTracker.received.data++;
      }
    },
  );
  parser5.execute(Buffer.concat([
    encodeFrame(0x1, 'A', { fin: false }),
    encodeFrame(0x0, 'B'.repeat(20), { fin: false }),
    encodeFrame(0x9, 'p'),
    encodeFrame(0x0, 'C', { fin: true }),
    encodeFrame(0x1, 'after'),
  ]));
  assert.deepStrictEqual(cdpMessages, [
    { opcode: 9, mask: false, payloadData: Buffer.from('p').toString('base64') },
    { opcode: 1, mask: false, payloadData: 'after' },
  ]);
}

// 2. Prelude skipper: interim 103 + case-insensitive 101 passes; non-websocket 101
//    and single-chunk > 64 KiB header before delimiter reject.
{
  let accepted = 0;
  let rejected = 0;
  const remainders = [];
  const skipper = new HttpUpgradePreludeSkipper({
    onAccepted: () => { accepted++; },
    onRejected: () => { rejected++; },
  });
  const payload = encodeFrame(0x1, 'hi');
  skipper.execute(
    Buffer.concat([
      Buffer.from(
        'HTTP/1.1 103 Early Hints\r\n' +
        'Link: </style.css>; rel=preload\r\n\r\n' +
        'HTTP/1.1 101 Switching Protocols\r\n' +
        'CONNECTION: keep-alive, Upgrade\r\n' +
        'UPGRADE: WebSocket\r\n\r\n',
        'latin1',
      ),
      payload,
    ]),
    (rem) => remainders.push(Buffer.from(rem)),
  );
  assert.strictEqual(accepted, 1);
  assert.strictEqual(rejected, 0);
  assert.deepStrictEqual(remainders, [payload]);

  let rejectedOtherProto = 0;
  const skipper2 = new HttpUpgradePreludeSkipper({
    onAccepted: common.mustNotCall(),
    onRejected: () => { rejectedOtherProto++; },
  });
  skipper2.execute(
    Buffer.from(
      'HTTP/1.1 101 Switching Protocols\r\n' +
      'Connection: Upgrade\r\n' +
      'Upgrade: h2c\r\n\r\n',
      'latin1',
    ),
    common.mustNotCall(),
  );
  assert.strictEqual(rejectedOtherProto, 1);

  let rejectedOversized = 0;
  const skipper3 = new HttpUpgradePreludeSkipper({
    onAccepted: common.mustNotCall(),
    onRejected: () => { rejectedOversized++; },
  });
  const hugeHeader =
    'HTTP/1.1 101 Switching Protocols\r\n' +
    'Connection: Upgrade\r\n' +
    'Upgrade: websocket\r\n' +
    `X-Pad: ${'a'.repeat(kMaxPreludeHeaderBytes)}\r\n\r\n`;
  skipper3.execute(Buffer.from(hugeHeader, 'latin1'), common.mustNotCall());
  assert.strictEqual(rejectedOversized, 1);

  // Boundary check: header exactly kMaxPreludeHeaderBytes with delimiter split
  // across chunks must behave identically to single-chunk delivery.
  const baseHeaders =
    'HTTP/1.1 101 Switching Protocols\r\n' +
    'Connection: Upgrade\r\n' +
    'Upgrade: websocket\r\n' +
    'X-Pad: ';
  const exactPadLen = kMaxPreludeHeaderBytes - baseHeaders.length;
  const exactBuf = Buffer.from(baseHeaders + 'a'.repeat(exactPadLen) + '\r\n\r\n', 'latin1');
  let exactAccepted = 0;
  const skipper4 = new HttpUpgradePreludeSkipper({
    onAccepted: () => { exactAccepted++; },
    onRejected: common.mustNotCall(),
  });
  skipper4.execute(exactBuf.subarray(0, kMaxPreludeHeaderBytes + 2), common.mustNotCall());
  skipper4.execute(exactBuf.subarray(kMaxPreludeHeaderBytes + 2), common.mustNotCall());
  assert.strictEqual(exactAccepted, 1);
}

// 3. Upgrade-only subscriber leaves stream untouched.
{
  const request = {
    url: '/upgrade-only',
    headers: { upgrade: 'websocket' },
  };
  const socketOrStream = new FakeDuplex();
  const socket = new EventEmitter();
  const originalPush = socketOrStream.push;
  const originalWrite = socketOrStream.write;
  const originalEnd = socketOrStream.end;

  const onUpgrade = common.mustCall((message) => {
    assert.strictEqual(message.request, request);
    assert.strictEqual(message.socketOrStream, socketOrStream);
    assert.deepStrictEqual(message.head, Buffer.from('head'));
    assert.strictEqual(message.protocol, 'websocket');
  });
  dc.subscribe('http.server.request.upgrade', onUpgrade);

  observeServerWebSocketUpgrade(request, socketOrStream, socket, Buffer.from('head'));

  assert.strictEqual(socketOrStream.push, originalPush);
  assert.strictEqual(socketOrStream.write, originalWrite);
  assert.strictEqual(socketOrStream.end, originalEnd);
  dc.unsubscribe('http.server.request.upgrade', onUpgrade);
}

// 4. Server upgrade: inbound frames wait until server writes accepted 101,
//    then replay in order; 2-arg write(str, cb) and end(chunk) work cleanly.
{
  const request = {
    url: '/frames',
    headers: { upgrade: ['keep-alive', 'websocket'] },
  };
  const socketOrStream = new FakeDuplex();
  const socket = new EventEmitter();
  const originalPush = socketOrStream.push;
  const originalWrite = socketOrStream.write;
  const originalEnd = socketOrStream.end;
  const requestHead = encodeFrame(0x1, 'hello', {
    masked: true,
    mask: Buffer.from([5, 6, 7, 8]),
  });
  const extendedPayload = 'a'.repeat(200);
  const extendedFrame = encodeFrame(0x1, extendedPayload, {
    masked: true,
    mask: Buffer.from([1, 3, 5, 7]),
  });
  const closeFrame = encodeFrame(0x8, Buffer.alloc(0), {
    masked: true,
    mask: Buffer.from([9, 10, 11, 12]),
  });
  const responseFrame = encodeFrame(0x2, Buffer.from([1, 2, 3]));
  const responsePrelude =
    'HTTP/1.1 101 Switching Protocols\r\n' +
    'Connection: Upgrade\r\n' +
    'Upgrade: websocket\r\n' +
    '\r\n';

  const receivedFrames = [];
  const sentFrames = [];

  const onReceived = common.mustCall((message) => {
    assert.strictEqual(message.request, request);
    assert.strictEqual(message.socket, socket);
    receivedFrames.push({
      opcode: message.opcode,
      fin: message.fin,
      masked: message.masked,
      compressed: message.compressed,
      payloadLength: message.payloadLength,
      payload: Buffer.from(message.payload),
    });
  }, 3);

  const onSent = common.mustCall((message) => {
    assert.strictEqual(message.request, request);
    assert.strictEqual(message.socket, socket);
    sentFrames.push({
      opcode: message.opcode,
      fin: message.fin,
      masked: message.masked,
      compressed: message.compressed,
      payloadLength: message.payloadLength,
      payload: Buffer.from(message.payload),
    });
  }, 2);

  dc.subscribe('websocket.server.frameReceived', onReceived);
  dc.subscribe('websocket.server.frameSent', onSent);

  observeServerWebSocketUpgrade(
    request,
    socketOrStream,
    socket,
    requestHead.subarray(0, 4),
  );

  // Inbound frames pushed before 101 must remain buffered until 101 is written.
  socketOrStream.push(requestHead.subarray(4));
  socketOrStream.push(extendedFrame);
  assert.strictEqual(receivedFrames.length, 0);

  // Exercise 2-argument write(string, callback) overload, split prelude, and end(chunk).
  socketOrStream.write(responsePrelude.slice(0, 20), () => {});
  assert.strictEqual(receivedFrames.length, 0);
  socketOrStream.write(Buffer.concat([
    Buffer.from(responsePrelude.slice(20), 'latin1'),
    responseFrame,
  ]));
  // Buffered inbound frames were flushed once 101 was accepted.
  assert.strictEqual(receivedFrames.length, 2);

  socketOrStream.push(closeFrame);
  socketOrStream.end(encodeFrame(0x8, Buffer.alloc(0)));

  socketOrStream.emit('close');

  assert.strictEqual(socketOrStream.push, originalPush);
  assert.strictEqual(socketOrStream.write, originalWrite);
  assert.strictEqual(socketOrStream.end, originalEnd);
  assert.deepStrictEqual(receivedFrames, [
    {
      opcode: 0x1,
      fin: true,
      masked: true,
      compressed: false,
      payloadLength: 5,
      payload: Buffer.from('hello'),
    },
    {
      opcode: 0x1,
      fin: true,
      masked: true,
      compressed: false,
      payloadLength: 200,
      payload: Buffer.from(extendedPayload),
    },
    {
      opcode: 0x8,
      fin: true,
      masked: true,
      compressed: false,
      payloadLength: 0,
      payload: Buffer.alloc(0),
    },
  ]);
  assert.deepStrictEqual(sentFrames, [
    {
      opcode: 0x2,
      fin: true,
      masked: false,
      compressed: false,
      payloadLength: 3,
      payload: Buffer.from([1, 2, 3]),
    },
    {
      opcode: 0x8,
      fin: true,
      masked: false,
      compressed: false,
      payloadLength: 0,
      payload: Buffer.alloc(0),
    },
  ]);

  dc.unsubscribe('websocket.server.frameReceived', onReceived);
  dc.unsubscribe('websocket.server.frameSent', onSent);
}

// 5. Rejected server upgrade (403) emits neither received nor sent frames,
//    and outer wrappers added after enable are preserved on cleanup.
{
  const request = {
    url: '/rejected',
    headers: { upgrade: 'websocket' },
  };
  const socketOrStream = new FakeDuplex();
  const socket = new EventEmitter();

  const onReceived = common.mustNotCall();
  const onSent = common.mustNotCall();
  dc.subscribe('websocket.server.frameReceived', onReceived);
  dc.subscribe('websocket.server.frameSent', onSent);

  observeServerWebSocketUpgrade(
    request,
    socketOrStream,
    socket,
    encodeFrame(0x1, 'early', { masked: true }),
  );

  socketOrStream.write(
    'HTTP/1.1 403 Forbidden\r\n' +
    'Content-Length: 7\r\n' +
    '\r\n',
  );
  socketOrStream.write(encodeFrame(0x1, 'nope!'));

  function outerWrite() { return true; }
  socketOrStream.write = outerWrite;
  socketOrStream.emit('close');
  assert.strictEqual(socketOrStream.write, outerWrite);

  dc.unsubscribe('websocket.server.frameReceived', onReceived);
  dc.unsubscribe('websocket.server.frameSent', onSent);
}

// 6. Observer uses errorMonitor (does not swallow unhandled 'error'), respects
//    setDefaultEncoding('latin1') including explicit empty encoding '',
//    preserves write order A-C-B when a multi-frame write triggers re-entrant B,
//    ignores writes after end(), and detaches when the last subscriber leaves.
{
  const request = {};
  const response = { statusCode: 101, headers: { upgrade: 'websocket' } };
  const socket = new FakeDuplex();
  socket.setDefaultEncoding('latin1');
  const originalWrite = socket.write;

  const frameA = encodeFrame(0x1, 'A', { masked: true });
  const frameB = encodeFrame(0x1, 'B', { masked: true });
  const frameC = encodeFrame(0x1, 'C', { masked: true });
  const observedOrder = [];

  const onSent = common.mustCall((message) => {
    const text = message.payload.toString('utf8');
    observedOrder.push(text);
    if (text === 'A') {
      socket.write(frameB);
    }
  }, 3);
  dc.subscribe('websocket.client.frameSent', onSent);

  observeClientWebSocketUpgrade(request, response, socket, Buffer.alloc(0));

  // Pass two frames in one latin1 write with explicit empty encoding '' so
  // underlying stream writes [A+C], then re-entrant [B], and observer emits A, C, B.
  const combinedAC = Buffer.concat([frameA, frameC]).toString('latin1');
  socket.write(combinedAC, '');

  assert.deepStrictEqual(observedOrder, ['A', 'C', 'B']);
  assert.strictEqual(socket.writtenChunks.length, 2);
  assert.strictEqual(socket.writtenChunks[0], combinedAC);
  assert.strictEqual(socket.writtenChunks[1], frameB);
  assert.strictEqual(request[kWebSocketSkippedSeq], undefined);

  // Writes after end() are rejected by stream and must not emit frames.
  socket.end();
  socket.write(encodeFrame(0x1, 'after-end', { masked: true }));
  assert.strictEqual(observedOrder.length, 3);

  // Unsubscribing cleans up wrappers on the next write without parsing.
  const socket2 = new FakeDuplex();
  const originalWrite2 = socket2.write;
  observeClientWebSocketUpgrade({}, response, socket2, Buffer.alloc(0));
  dc.unsubscribe('websocket.client.frameSent', onSent);
  socket2.write(encodeFrame(0x1, 'D', { masked: true }));
  assert.strictEqual(socket2.write, originalWrite2);

  // Re-attach and verify unhandled 'error' still throws while cleaning up.
  const socket3 = new FakeDuplex();
  const originalWrite3 = socket3.write;
  const onSent2 = common.mustNotCall();
  dc.subscribe('websocket.client.frameSent', onSent2);
  observeClientWebSocketUpgrade({}, response, socket3, Buffer.alloc(0));
  assert.throws(() => {
    socket3.emit('error', new Error('unhandled-boom'));
  }, { message: 'unhandled-boom' });
  assert.strictEqual(socket3.write, originalWrite3);
  assert.strictEqual(socket.write !== originalWrite, true);
  socket.emit('close');
  assert.strictEqual(socket.write, originalWrite);
  dc.unsubscribe('websocket.client.frameSent', onSent2);
}
