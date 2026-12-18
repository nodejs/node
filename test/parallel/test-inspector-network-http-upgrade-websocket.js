// Flags: --inspect=0 --experimental-network-inspection
'use strict';
const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
common.skipIfInspectorDisabled();

const assert = require('node:assert');
const crypto = require('node:crypto');
const dc = require('node:diagnostics_channel');
const { once } = require('node:events');
const http = require('node:http');
const inspector = require('node:inspector/promises');
const zlib = require('node:zlib');
const WebSocketServer = require('../common/websocket-server');

function encodeFrame(opcode, payload, {
  fin = true,
  masked = false,
  compressed = false,
  mask = Buffer.from([1, 2, 3, 4]),
} = {}) {
  payload = typeof payload === 'string' ? Buffer.from(payload) : payload;

  const header = [
    (fin ? 0x80 : 0) | (compressed ? 0x40 : 0) | opcode,
  ];

  if (payload.byteLength < 126) {
    header.push((masked ? 0x80 : 0) | payload.byteLength);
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

function createFrameReader(onFrame) {
  let buf = Buffer.alloc(0);
  return (chunk) => {
    buf = Buffer.concat([buf, chunk]);
    while (buf.byteLength >= 2) {
      const opcode = buf[0] & 0x0f;
      const masked = Boolean(buf[1] & 0x80);
      const len = buf[1] & 0x7f;
      const headerLen = 2 + (masked ? 4 : 0);
      if (buf.byteLength < headerLen + len) break;
      const payload = Buffer.from(buf.subarray(headerLen, headerLen + len));
      buf = buf.subarray(headerLen + len);
      onFrame({ opcode, payload });
    }
  };
}

const session = new inspector.Session();
session.connect();

async function testUpgradedWebSocket() {
  const server = new WebSocketServer({});
  await server.start();

  const host = '127.0.0.1';
  const wsUrl = `ws://${host}:${server.port}/`;
  const httpEvents = {
    requestWillBeSent: [],
    responseReceived: [],
    loadingFinished: [],
  };

  const onRequestWillBeSent = (message) => httpEvents.requestWillBeSent.push(message);
  const onResponseReceived = (message) => httpEvents.responseReceived.push(message);
  const onLoadingFinished = (message) => httpEvents.loadingFinished.push(message);

  session.on('Network.requestWillBeSent', onRequestWillBeSent);
  session.on('Network.responseReceived', onResponseReceived);
  session.on('Network.loadingFinished', onLoadingFinished);

  let requestId;
  let handshakeSentTimestamp;
  const created = once(session, 'Network.webSocketCreated').then(common.mustCall(([message]) => {
    assert.strictEqual(message.method, 'Network.webSocketCreated');
    assert.strictEqual(message.params.url, wsUrl);
    assert.strictEqual(typeof message.params.requestId, 'string');
    assert.strictEqual(message.params.initiator.type, 'script');
    assert.ok(
      message.params.initiator.stack.callFrames.some(
        (frame) => frame.functionName === 'openWebSocketUpgrade',
      ),
      'Expected webSocketCreated initiator stack to capture request creation site',
    );
    requestId = message.params.requestId;
  }));

  const willSend = once(session, 'Network.webSocketWillSendHandshakeRequest').then(common.mustCall(([message]) => {
    assert.strictEqual(message.params.requestId, requestId);
    assert.strictEqual(typeof message.params.timestamp, 'number');
    handshakeSentTimestamp = message.params.timestamp;
    // CDP TimeSinceEpoch is in Unix epoch seconds.
    assert.ok(message.params.wallTime > 1e9 && message.params.wallTime < 1e11);
    assert.strictEqual(message.params.request.headers.upgrade, 'websocket');
    assert.strictEqual(message.params.request.headers.connection, 'Upgrade');
    assert.strictEqual(message.params.request.headers['sec-websocket-version'], '13');
    assert.ok(message.params.request.headers['sec-websocket-key']);
  }));

  const handshake = once(session, 'Network.webSocketHandshakeResponseReceived').then(common.mustCall(([message]) => {
    assert.strictEqual(message.params.requestId, requestId);
    assert.strictEqual(message.params.response.status, 101);
    assert.strictEqual(message.params.response.statusText, 'Switching Protocols');
    assert.strictEqual(message.params.response.headers.upgrade, 'websocket');
    assert.strictEqual(message.params.response.headers.connection, 'Upgrade');
    assert.ok(message.params.timestamp >= handshakeSentTimestamp);
  }));

  const sentFrames = [];
  const onFrameSent = (message) => sentFrames.push(message.params);
  session.on('Network.webSocketFrameSent', onFrameSent);

  const receivedFrames = [];
  const onFrameReceived = (message) => receivedFrames.push(message.params);
  session.on('Network.webSocketFrameReceived', onFrameReceived);

  const closed = once(session, 'Network.webSocketClosed').then(common.mustCall(([message]) => {
    assert.strictEqual(message.method, 'Network.webSocketClosed');
    assert.strictEqual(message.params.requestId, requestId);
    assert.strictEqual(typeof message.params.timestamp, 'number');
  }));

  const binaryPayload = Buffer.from([1, 2, 3, 4]);

  function openWebSocketUpgrade() {
    return http.get({
      host,
      port: server.port,
      headers: {
        'Connection': 'Upgrade',
        'Upgrade': 'websocket',
        'Sec-WebSocket-Key': 'dGhlIHNhbXBsZSBub25jZQ==',
        'Sec-WebSocket-Version': '13',
      },
    });
  }

  const req = openWebSocketUpgrade();
  req.on('error', common.mustNotCall());
  req.on('upgrade', common.mustCall((response, socket, head) => {
    assert.ok(head instanceof Buffer);
    assert.strictEqual(response.statusCode, 101);
    socket.on('error', common.mustNotCall());
    let serverTextCount = 0;
    const onServerFrame = createFrameReader(({ opcode }) => {
      if (opcode !== 0x1) return;
      serverTextCount++;
      if (serverTextCount === 1) {
        socket.write(encodeFrame(0x2, binaryPayload, { masked: true }));
      } else if (serverTextCount === 2) {
        socket.end(encodeFrame(0x8, Buffer.alloc(0), { masked: true }));
      }
    });
    socket.on('data', onServerFrame);
    if (head.byteLength > 0) onServerFrame(head);
    socket.write(encodeFrame(0x1, 'hello', { masked: true }));
  }));

  await Promise.all([created, willSend, handshake, closed]);

  assert.strictEqual(sentFrames.length, 3);
  assert.strictEqual(sentFrames[0].requestId, requestId);
  assert.deepStrictEqual(sentFrames[0].response, {
    opcode: 1,
    mask: true,
    payloadData: 'hello',
  });
  assert.strictEqual(sentFrames[1].requestId, requestId);
  assert.deepStrictEqual(sentFrames[1].response, {
    opcode: 2,
    mask: true,
    payloadData: binaryPayload.toString('base64'),
  });
  assert.strictEqual(sentFrames[2].requestId, requestId);
  assert.deepStrictEqual(sentFrames[2].response, {
    opcode: 8,
    mask: true,
    payloadData: '',
  });

  const textReceived = receivedFrames.filter((frame) => frame.response.opcode === 1);
  assert.strictEqual(textReceived.length, 2);
  assert.strictEqual(textReceived[0].requestId, requestId);
  assert.deepStrictEqual(textReceived[0].response, {
    opcode: 1,
    mask: false,
    payloadData: 'Hello from server!',
  });

  assert.deepStrictEqual(httpEvents, {
    requestWillBeSent: [],
    responseReceived: [],
    loadingFinished: [],
  });

  session.off('Network.requestWillBeSent', onRequestWillBeSent);
  session.off('Network.responseReceived', onResponseReceived);
  session.off('Network.loadingFinished', onLoadingFinished);
  session.off('Network.webSocketFrameSent', onFrameSent);
  session.off('Network.webSocketFrameReceived', onFrameReceived);
  server.server.close();
}

async function testRawHeadersFragmentedUtf8AndCompression() {
  const server = http.createServer(common.mustNotCall());
  server.on('upgrade', common.mustCall((req, socket) => {
    const key = req.headers['sec-websocket-key'];
    const accept = crypto
      .createHash('sha1')
      .update(key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11')
      .digest('base64');

    // Delay the 101 slightly to verify handshake timestamps reflect send vs receive.
    setTimeout(common.mustCall(async () => {
      socket.write(
        'HTTP/1.1 101 Switching Protocols\r\n' +
        'Upgrade: websocket\r\n' +
        'Connection: Upgrade\r\n' +
        `Sec-WebSocket-Accept: ${accept}\r\n` +
        'Sec-WebSocket-Extensions: permessage-deflate\r\n' +
        '\r\n',
      );

      // Split a multi-byte UTF-8 character across two fragments with an
      // interleaved ping control frame in the middle.
      const utf8Bytes = Buffer.from('你好🚀', 'utf8');
      const frag1 = encodeFrame(0x1, utf8Bytes.subarray(0, 4), { fin: false });
      const ping = encodeFrame(0x9, Buffer.from('p'));
      const frag2 = encodeFrame(0x0, utf8Bytes.subarray(4), { fin: true });

      // Also send two consecutive permessage-deflate compressed messages sharing
      // one LZ77 context takeover window (RFC 7692 section 7.2.2).
      const deflater = zlib.createDeflateRaw();
      function compressMessage(text) {
        return new Promise((resolve) => {
          const chunks = [];
          const onData = (c) => chunks.push(c);
          deflater.on('data', onData);
          deflater.write(Buffer.from(text, 'utf8'));
          deflater.flush(zlib.constants.Z_SYNC_FLUSH, () => {
            deflater.off('data', onData);
            const raw = Buffer.concat(chunks);
            resolve(raw.subarray(0, raw.byteLength - 4));
          });
        });
      }
      const comp1 = await compressMessage('compressed-shared-prefix-message-1');
      const comp2 = await compressMessage('compressed-shared-prefix-message-2');
      deflater.close();
      const comp1Frame = encodeFrame(0x1, comp1, { compressed: true });
      const comp2Frame = encodeFrame(0x1, comp2, { compressed: true });
      socket.write(Buffer.concat([frag1, ping, frag2, comp1Frame, comp2Frame]));
      socket.end(encodeFrame(0x8, Buffer.alloc(0)));
    }), 50);
  }));

  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();

  const onHttpReq = common.mustNotCall();
  session.on('Network.requestWillBeSent', onHttpReq);

  const created = once(session, 'Network.webSocketCreated');
  const willSend = once(session, 'Network.webSocketWillSendHandshakeRequest');
  const handshake = once(session, 'Network.webSocketHandshakeResponseReceived');
  const closed = once(session, 'Network.webSocketClosed');

  const received = [];
  const onReceived = (m) => received.push(m.params.response);
  session.on('Network.webSocketFrameReceived', onReceived);

  function openRawHeaderWebSocket() {
    // Raw header array without explicit Host header exercises authority fallback
    // and flushHeaders() send-time capture before end().
    const r = http.request({
      host: '127.0.0.1',
      port,
      path: '/raw',
      headers: [
        'Connection', 'Upgrade',
        'Upgrade', 'websocket',
        'Sec-WebSocket-Key', 'dGhlIHNhbXBsZSBub25jZQ==',
        'Sec-WebSocket-Version', '13',
        'Sec-WebSocket-Extensions', 'permessage-deflate',
        'X-Multi', 'one',
        'X-Multi', 'two',
        'X-Multi', 'three',
      ],
    });
    r.flushHeaders();
    return r;
  }

  const beforeWallSec = Date.now() / 1000;
  const req = openRawHeaderWebSocket();
  req.on('error', common.mustNotCall());
  req.on('upgrade', common.mustCall((res, socket) => {
    socket.resume();
    socket.on('end', () => socket.end());
  }));

  const [[createdMsg], [willSendMsg], [handshakeMsg]] = await Promise.all([
    created,
    willSend,
    handshake,
    closed,
  ]);
  const afterWallSec = Date.now() / 1000;

  assert.strictEqual(createdMsg.params.url, `ws://127.0.0.1:${port}/raw`);
  assert.ok(
    createdMsg.params.initiator.stack.callFrames.some(
      (f) => f.functionName === 'openRawHeaderWebSocket',
    ),
  );
  assert.strictEqual(willSendMsg.params.request.headers.upgrade, 'websocket');
  assert.strictEqual(willSendMsg.params.request.headers['x-multi'], 'one, two, three');
  // Verify flushHeaders() captured send time before the 50ms delayed 101,
  // and wallTime preserves full Unix epoch second precision across CDP JSON.
  assert.ok(handshakeMsg.params.timestamp - willSendMsg.params.timestamp >= 0.03);
  assert.ok(willSendMsg.params.wallTime >= beforeWallSec - 1);
  assert.ok(willSendMsg.params.wallTime <= afterWallSec + 1);

  assert.deepStrictEqual(received, [
    { opcode: 9, mask: false, payloadData: Buffer.from('p').toString('base64') },
    { opcode: 1, mask: false, payloadData: '你好🚀' },
    { opcode: 1, mask: false, payloadData: 'compressed-shared-prefix-message-1' },
    { opcode: 1, mask: false, payloadData: 'compressed-shared-prefix-message-2' },
    { opcode: 8, mask: false, payloadData: '' },
  ]);

  session.off('Network.requestWillBeSent', onHttpReq);
  session.off('Network.webSocketFrameReceived', onReceived);
  server.close();
}

async function testRejectedUpgradeWithBodyFallsBackToHttp() {
  const server = http.createServer(common.mustCall((req, res) => {
    let body = '';
    req.setEncoding('utf8');
    req.on('data', (chunk) => { body += chunk; });
    req.on('end', common.mustCall(() => {
      assert.strictEqual(body, 'provisional-post-body');
      res.writeHead(403, {
        'Content-Type': 'text/plain',
        'Connection': 'close',
      });
      res.end('denied');
    }));
  }));

  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();

  const onWsCreated = common.mustNotCall();
  session.on('Network.webSocketCreated', onWsCreated);

  const willBeSent = once(session, 'Network.requestWillBeSent');
  const responseReceived = once(session, 'Network.responseReceived');
  const loadingFinished = once(session, 'Network.loadingFinished');

  const req = http.request({
    host: '127.0.0.1',
    port,
    path: '/rejected',
    method: 'POST',
    headers: {
      'Content-Type': 'text/plain; charset=utf-8',
    },
  });
  // Set Upgrade header after construction to exercise deferred detection.
  req.setHeader('Connection', 'Upgrade');
  req.setHeader('Upgrade', 'websocket');
  req.on('error', common.mustNotCall());
  req.on('response', common.mustCall((res) => {
    assert.strictEqual(res.statusCode, 403);
    res.resume();
  }));
  req.end('provisional-post-body');

  const [[reqMsg], [resMsg], [finMsg]] = await Promise.all([
    willBeSent,
    responseReceived,
    loadingFinished,
  ]);
  assert.strictEqual(reqMsg.params.request.url, `http://127.0.0.1:${port}/rejected`);
  assert.strictEqual(reqMsg.params.request.hasPostData, true);
  assert.strictEqual(resMsg.params.requestId, reqMsg.params.requestId);
  assert.strictEqual(resMsg.params.response.status, 403);
  assert.strictEqual(finMsg.params.requestId, reqMsg.params.requestId);

  const { postData } = await session.post('Network.getRequestPostData', {
    requestId: reqMsg.params.requestId,
  });
  assert.strictEqual(postData, 'provisional-post-body');

  session.off('Network.webSocketCreated', onWsCreated);
  server.close();
}

async function testUpgradeWithoutListenerReportsFailure() {
  const server = http.createServer(common.mustNotCall());
  server.on('upgrade', common.mustCall((req, socket) => {
    socket.end(
      'HTTP/1.1 101 Switching Protocols\r\n' +
      'Connection: Upgrade\r\n' +
      'Upgrade: websocket\r\n' +
      '\r\n',
    );
  }));

  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();

  const willBeSent = once(session, 'Network.requestWillBeSent');
  const loadingFailed = once(session, 'Network.loadingFailed');

  const req = http.get({
    host: '127.0.0.1',
    port,
    path: '/no-listener',
    headers: {
      Connection: 'Upgrade',
      Upgrade: 'websocket',
    },
  });
  req.on('error', common.mustNotCall());

  const [[reqMsg], [failMsg]] = await Promise.all([willBeSent, loadingFailed]);
  assert.strictEqual(reqMsg.params.request.url, `http://127.0.0.1:${port}/no-listener`);
  assert.strictEqual(failMsg.params.requestId, reqMsg.params.requestId);
  assert.match(failMsg.params.errorText, /no upgrade listener/i);

  server.close();
}

async function testLateSessionGetsNoOrphanEventsAndNonWsUpgrade() {
  // 1. Late session enabled after handshake must not receive orphan frame/close events.
  const server = new WebSocketServer({});
  await server.start();

  const created = once(session, 'Network.webSocketCreated');
  const handshake = once(session, 'Network.webSocketHandshakeResponseReceived');
  const closed = once(session, 'Network.webSocketClosed');

  let clientSocket;
  const req = http.get({
    host: '127.0.0.1',
    port: server.port,
    headers: {
      'Connection': 'Upgrade',
      'Upgrade': 'websocket',
      'Sec-WebSocket-Key': 'dGhlIHNhbXBsZSBub25jZQ==',
      'Sec-WebSocket-Version': '13',
    },
  });
  req.on('error', common.mustNotCall());
  const upgraded = new Promise((resolve) => {
    req.on('upgrade', common.mustCall((res, socket) => {
      clientSocket = socket;
      socket.resume();
      resolve();
    }));
  });

  await Promise.all([created, handshake, upgraded]);

  const lateSession = new inspector.Session();
  lateSession.connect();
  await lateSession.post('Network.enable');
  const orphanEvents = [];
  lateSession.on('Network.webSocketFrameSent', (m) => orphanEvents.push(m));
  lateSession.on('Network.webSocketFrameReceived', (m) => orphanEvents.push(m));
  lateSession.on('Network.webSocketClosed', (m) => orphanEvents.push(m));

  const frameRecv = once(session, 'Network.webSocketFrameReceived');
  clientSocket.write(encodeFrame(0x1, 'after-late-enable', { masked: true }));
  await frameRecv;
  clientSocket.end(encodeFrame(0x8, Buffer.alloc(0), { masked: true }));
  await closed;

  assert.deepStrictEqual(orphanEvents, []);
  lateSession.disconnect();
  server.server.close();

  // 2. Offering `websocket, h2c` where server selects `h2c` and app handles
  //    'upgrade' must not falsely report loadingFailed.
  const h2cServer = http.createServer(common.mustNotCall());
  h2cServer.on('upgrade', common.mustCall((r, socket) => {
    socket.end(
      'HTTP/1.1 101 Switching Protocols\r\n' +
      'Connection: Upgrade\r\n' +
      'Upgrade: h2c\r\n\r\n',
    );
  }));
  await new Promise((resolve) => h2cServer.listen(0, '127.0.0.1', resolve));

  const onUnexpectedFail = common.mustNotCall();
  session.on('Network.loadingFailed', onUnexpectedFail);

  const h2cReq = http.get({
    host: '127.0.0.1',
    port: h2cServer.address().port,
    headers: {
      Connection: 'Upgrade',
      Upgrade: 'websocket, h2c',
    },
  });
  h2cReq.on('error', common.mustNotCall());
  await new Promise((resolve) => {
    h2cReq.on('upgrade', common.mustCall((res, socket) => {
      assert.strictEqual(res.headers.upgrade, 'h2c');
      socket.resume();
      socket.on('close', resolve);
    }));
  });
  await new Promise((resolve) => setImmediate(resolve));
  session.off('Network.loadingFailed', onUnexpectedFail);
  h2cServer.close();
}

async function testRejectedOversizedBodyDoesNotReturnEmptyString() {
  const server = http.createServer(common.mustCall((req, res) => {
    req.resume();
    req.on('end', common.mustCall(() => {
      res.writeHead(403, {
        'Content-Type': 'text/plain',
        'Connection': 'close',
      });
      res.end('denied');
    }));
  }));
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();

  const willBeSent = once(session, 'Network.requestWillBeSent');
  const loadingFinished = once(session, 'Network.loadingFinished');

  const req = http.request({
    host: '127.0.0.1',
    port,
    path: '/oversized-rejected',
    method: 'POST',
    headers: {
      'Connection': 'Upgrade',
      'Upgrade': 'websocket',
      'Content-Type': 'text/plain; charset=utf-8',
    },
  });
  req.on('error', common.mustNotCall());
  req.on('response', common.mustCall((res) => {
    assert.strictEqual(res.statusCode, 403);
    res.resume();
  }));
  // Exceed the 5 MiB provisional staging cap.
  req.end(Buffer.alloc(6 * 1024 * 1024, 0x61));

  const [[reqMsg]] = await Promise.all([willBeSent, loadingFinished]);
  assert.strictEqual(reqMsg.params.request.hasPostData, true);
  await assert.rejects(
    session.post('Network.getRequestPostData', { requestId: reqMsg.params.requestId }),
    { message: /not finished|not found/i },
  );
  server.close();
}

async function testFailedUpgradeWithBodyReportsErrorFallback() {
  // Bind and immediately close a server to get an unreachable port so the
  // provisional upgrade request with a body fails with a transport error.
  const tempServer = http.createServer();
  await new Promise((resolve) => tempServer.listen(0, '127.0.0.1', resolve));
  const { port } = tempServer.address();
  await new Promise((resolve) => tempServer.close(resolve));

  const willBeSent = once(session, 'Network.requestWillBeSent');
  const loadingFailed = once(session, 'Network.loadingFailed');

  const req = http.request({
    host: '127.0.0.1',
    port,
    path: '/connect-error',
    method: 'POST',
    headers: {
      'Connection': 'Upgrade',
      'Upgrade': 'websocket',
      'Content-Type': 'text/plain; charset=utf-8',
    },
  });
  req.on('error', common.mustCall());
  req.end('error-fallback-body');

  const [[reqMsg], [failMsg]] = await Promise.all([willBeSent, loadingFailed]);
  assert.strictEqual(reqMsg.params.request.url, `http://127.0.0.1:${port}/connect-error`);
  assert.strictEqual(reqMsg.params.request.hasPostData, true);
  assert.strictEqual(failMsg.params.requestId, reqMsg.params.requestId);
  assert.ok(failMsg.params.errorText.length > 0);
}

async function testDestroyedUpgradeAndDefensiveGuards() {
  // 1. Provisional upgrade request with body destroyed before receiving a response
  //    cleans up pending state without emitting spurious WebSocket events.
  const holdServer = http.createServer(common.mustCall((req) => {
    req.resume();
  }));
  await new Promise((resolve) => holdServer.listen(0, '127.0.0.1', resolve));

  const onWsCreated = common.mustNotCall();
  session.on('Network.webSocketCreated', onWsCreated);

  const req = http.request({
    host: '127.0.0.1',
    port: holdServer.address().port,
    path: '/aborted-upgrade',
    method: 'POST',
    headers: {
      Connection: 'Upgrade',
      Upgrade: 'websocket',
    },
  });
  req.on('error', () => {});
  req.write('partial-body');
  await new Promise((resolve) => {
    req.once('close', resolve);
    setTimeout(() => req.destroy(), 20);
  });
  session.off('Network.webSocketCreated', onWsCreated);
  holdServer.closeAllConnections();
  holdServer.close();

  // 2. Late-enabled upgrade (request created before Network.enable) still
  //    assigns a requestId and emits the WebSocket lifecycle.
  await session.post('Network.disable');
  const wsServer = new WebSocketServer({});
  await wsServer.start();

  const lateReq = http.get({
    host: '127.0.0.1',
    port: wsServer.port,
    path: '/late-enable',
    headers: {
      'Connection': 'Upgrade',
      'Upgrade': 'websocket',
      'Sec-WebSocket-Key': 'dGhlIHNhbXBsZSBub25jZQ==',
      'Sec-WebSocket-Version': '13',
    },
  });
  lateReq.on('error', common.mustNotCall());
  await session.post('Network.enable');

  const lateCreated = once(session, 'Network.webSocketCreated');
  const lateClosed = once(session, 'Network.webSocketClosed');
  lateReq.on('upgrade', common.mustCall((res, socket) => {
    socket.end(encodeFrame(0x8, Buffer.alloc(0), { masked: true }));
    socket.resume();
  }));
  const [[createdMsg]] = await Promise.all([lateCreated, lateClosed]);
  assert.strictEqual(createdMsg.params.url, `ws://127.0.0.1:${wsServer.port}/late-enable`);
  wsServer.server.close();

  // 3. Defensive guards: frame/HTTP events for untracked or already-upgraded
  //    requests are ignored cleanly.
  const untracked = {};
  dc.channel('websocket.client.frameSent').publish({
    request: untracked, opcode: 1, fin: true, masked: true, compressed: false, payload: Buffer.from('x'),
  });
  dc.channel('websocket.client.frameReceived').publish({
    request: untracked, opcode: 1, fin: true, masked: false, compressed: false, payload: Buffer.from('x'),
  });
  dc.channel('http.client.request.error').publish({
    request: lateReq, error: new Error('ignored-after-upgrade'),
  });
  dc.channel('http.client.request.bodyChunkSent').publish({
    request: lateReq, chunk: Buffer.from('ignored'),
  });
  dc.channel('http.client.request.bodySent').publish({
    request: lateReq,
  });
  dc.channel('http.client.response.bodyChunkReceived').publish({
    request: lateReq, chunk: Buffer.from('ignored'),
  });
  dc.channel('http.client.response.finish').publish({
    request: lateReq, response: { headers: {}, statusCode: 200, once() {} },
  });
}

async function test() {
  await session.post('Network.enable');
  await testUpgradedWebSocket();
  await testRawHeadersFragmentedUtf8AndCompression();
  await testRejectedUpgradeWithBodyFallsBackToHttp();
  await testUpgradeWithoutListenerReportsFailure();
  await testRejectedOversizedBodyDoesNotReturnEmptyString();
  await testFailedUpgradeWithBodyReportsErrorFallback();
  await testDestroyedUpgradeAndDefensiveGuards();
  await testLateSessionGetsNoOrphanEventsAndNonWsUpgrade();
  session.disconnect();
}

test().then(common.mustCall());
