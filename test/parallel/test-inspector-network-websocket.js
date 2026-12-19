// Flags: --inspect=0 --experimental-network-inspection
'use strict';
const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
common.skipIfInspectorDisabled();

const assert = require('node:assert');
const crypto = require('node:crypto');
const http = require('node:http');
const { once } = require('node:events');
const inspector = require('node:inspector/promises');
const dc = require('diagnostics_channel');

const undiciFrameRE = 'undici' in process.versions ? /^node:internal\/deps\/undici\/undici$/u : /undici/u;
const testFileRE = /test-inspector-network-websocket\.js$/u;
const WS_GUID = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11';

const session = new inspector.Session();
session.connect();

dc.channel('undici:websocket:socket_error').subscribe((message) => {
  console.error('WebSocket error:', message);
});

function findFrameInInitiator(regex, initiator) {
  return initiator.stack.callFrames.find((it) => regex.test(it.url));
}

function encodeServerFrame(opcode, payload) {
  const buf = Buffer.isBuffer(payload) ? payload : Buffer.from(payload);
  const len = buf.length;
  let header;
  if (len < 126) {
    header = Buffer.from([0x80 | opcode, len]);
  } else if (len < 65536) {
    header = Buffer.alloc(4);
    header[0] = 0x80 | opcode;
    header[1] = 126;
    header.writeUInt16BE(len, 2);
  } else {
    throw new Error('Payload too large for test helper');
  }
  return Buffer.concat([header, buf]);
}

function createTestServer({ customHeaders = [], onUpgradeSocket }) {
  const server = http.createServer((req, res) => {
    res.writeHead(403, { 'content-type': 'text/plain' });
    res.end('Forbidden');
  });

  server.on('upgrade', (req, socket) => {
    const key = req.headers['sec-websocket-key'];
    const acceptKey = crypto
      .createHash('sha1')
      .update(key + WS_GUID, 'binary')
      .digest('base64');

    const responseHeaders = [
      'HTTP/1.1 101 Switching Protocols',
      'Upgrade: websocket',
      'Connection: Upgrade',
      `Sec-WebSocket-Accept: ${acceptKey}`,
      ...customHeaders,
    ];
    socket.write(`${responseHeaders.join('\r\n')}\r\n\r\n`);
    onUpgradeSocket(req, socket);
  });

  return server;
}

async function testFullLifecycleAndFrames() {
  const CUSTOM_HEADER_NAME = 'X-Custom-Header';
  const CUSTOM_HEADER_VALUE = 'CustomHeaderValue';

  const server = createTestServer({
    customHeaders: [
      `${CUSTOM_HEADER_NAME}: ${CUSTOM_HEADER_VALUE}`,
      'Sec-WebSocket-Protocol: chat',
    ],
    onUpgradeSocket(_req, socket) {
      let replied = false;
      socket.on('data', (buffer) => {
        const opcode = buffer[0] & 0x0f;
        if (opcode === 0x8) {
          socket.write(Buffer.from([0x88, 0x00]));
          socket.end();
          return;
        }
        if (!replied) {
          replied = true;
          socket.write(encodeServerFrame(0x1, 'Hello from server!'));
          socket.write(encodeServerFrame(0x2, Buffer.from([0xde, 0xad, 0xbe, 0xef])));
        }
      });
    },
  });

  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();
  const url = `ws://127.0.0.1:${port}/`;

  const unexpectedHttpRequests = [];
  const sentFrames = [];
  const receivedFrames = [];
  const eventOrder = [];
  let requestId;

  const onHttpRequest = (msg) => unexpectedHttpRequests.push(msg);
  const onFrameSent = (msg) => {
    if (msg.params.requestId === requestId) {
      sentFrames.push(msg.params);
    }
  };
  const onFrameReceived = (msg) => {
    if (msg.params.requestId === requestId) {
      receivedFrames.push(msg.params);
    }
  };

  session.on('Network.requestWillBeSent', onHttpRequest);
  session.on('Network.webSocketFrameSent', onFrameSent);
  session.on('Network.webSocketFrameReceived', onFrameReceived);

  const createdPromise = once(session, 'Network.webSocketCreated').then(([message]) => {
    eventOrder.push('created');
    assert.strictEqual(message.method, 'Network.webSocketCreated');
    assert.strictEqual(message.params.url, url);
    assert.ok(message.params.requestId);
    assert.strictEqual(typeof message.params.initiator, 'object');
    assert.strictEqual(message.params.initiator.type, 'script');
    assert.ok(findFrameInInitiator(undiciFrameRE, message.params.initiator));
    assert.ok(findFrameInInitiator(testFileRE, message.params.initiator));
    requestId = message.params.requestId;
  });

  const handshakeReqPromise = once(session, 'Network.webSocketWillSendHandshakeRequest').then(([message]) => {
    eventOrder.push('handshakeRequest');
    assert.strictEqual(message.params.requestId, requestId);
    assert.strictEqual(typeof message.params.timestamp, 'number');
    assert.strictEqual(typeof message.params.wallTime, 'number');
    assert.strictEqual(message.params.request.headers['sec-websocket-version'], '13');
    assert.strictEqual(message.params.request.headers['sec-websocket-protocol'], 'chat');
    assert.ok(message.params.request.headers['sec-websocket-key']);
  });

  const handshakeResPromise = once(session, 'Network.webSocketHandshakeResponseReceived').then(([message]) => {
    eventOrder.push('handshakeResponse');
    assert.strictEqual(message.params.requestId, requestId);
    assert.strictEqual(message.params.response.status, 101);
    assert.strictEqual(message.params.response.statusText, 'Switching Protocols');
    assert.strictEqual(message.params.response.headers.upgrade, 'websocket');
    assert.strictEqual(message.params.response.headers.connection, 'Upgrade');
    assert.ok(message.params.response.headers['sec-websocket-accept']);
    assert.ok(message.params.response.headers['sec-websocket-accept'].length > 0);
    assert.strictEqual(
      message.params.response.headers[CUSTOM_HEADER_NAME.toLowerCase()],
      CUSTOM_HEADER_VALUE,
    );
    assert.strictEqual(typeof message.params.timestamp, 'number');
  });

  const closedPromise = once(session, 'Network.webSocketClosed').then(([message]) => {
    eventOrder.push('closed');
    assert.strictEqual(message.method, 'Network.webSocketClosed');
    assert.strictEqual(message.params.requestId, requestId);
    assert.strictEqual(typeof message.params.timestamp, 'number');
  });

  const socket = new WebSocket(url, ['chat']);
  let receivedMsgCount = 0;
  const bothMessages = new Promise((resolve) => {
    socket.addEventListener('message', () => {
      receivedMsgCount++;
      if (receivedMsgCount === 2) resolve();
    });
  });

  await once(socket, 'open');
  socket.send('Hello from client!');
  socket.send(new Uint8Array([1, 2, 3, 4]));
  socket.send(new Blob([new Uint8Array([9, 8, 7])]));

  await bothMessages;
  socket.close(1000, 'bye');

  await Promise.all([createdPromise, handshakeReqPromise, handshakeResPromise, closedPromise]);

  session.off('Network.requestWillBeSent', onHttpRequest);
  session.off('Network.webSocketFrameSent', onFrameSent);
  session.off('Network.webSocketFrameReceived', onFrameReceived);
  server.close();

  assert.strictEqual(unexpectedHttpRequests.length, 0);
  assert.deepStrictEqual(eventOrder, ['created', 'handshakeRequest', 'handshakeResponse', 'closed']);

  const sentText = sentFrames.find((f) => f.response.opcode === 1);
  assert.ok(sentText);
  assert.strictEqual(sentText.response.mask, true);
  assert.strictEqual(sentText.response.payloadData, 'Hello from client!');

  const sentBinaries = sentFrames.filter((f) => f.response.opcode === 2);
  assert.strictEqual(sentBinaries.length, 2);
  assert.strictEqual(sentBinaries[0].response.mask, true);
  assert.strictEqual(sentBinaries[0].response.payloadData, Buffer.from([1, 2, 3, 4]).toString('base64'));
  assert.strictEqual(sentBinaries[1].response.mask, true);
  assert.strictEqual(sentBinaries[1].response.payloadData, Buffer.from([9, 8, 7]).toString('base64'));

  const sentClose = sentFrames.find((f) => f.response.opcode === 8);
  assert.ok(sentClose);
  assert.strictEqual(sentClose.response.mask, true);

  const recvText = receivedFrames.find((f) => f.response.opcode === 1);
  assert.ok(recvText);
  assert.strictEqual(recvText.response.mask, false);
  assert.strictEqual(recvText.response.payloadData, 'Hello from server!');

  const recvBinary = receivedFrames.find((f) => f.response.opcode === 2);
  assert.ok(recvBinary);
  assert.strictEqual(recvBinary.response.mask, false);
  assert.strictEqual(
    recvBinary.response.payloadData,
    Buffer.from([0xde, 0xad, 0xbe, 0xef]).toString('base64'),
  );
}

async function testFrameError() {
  const server = createTestServer({
    onUpgradeSocket(_req, socket) {
      // FIN=1, opcode=0x3 (invalid reserved opcode), length=0
      socket.write(Buffer.from([0x83, 0x00]));
    },
  });

  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();
  const url = `ws://127.0.0.1:${port}/error`;

  let requestId;
  const createdPromise = once(session, 'Network.webSocketCreated').then(([msg]) => {
    requestId = msg.params.requestId;
  });
  const frameErrorPromise = once(session, 'Network.webSocketFrameError').then(([msg]) => {
    assert.strictEqual(msg.params.requestId, requestId);
    assert.strictEqual(typeof msg.params.timestamp, 'number');
    assert.match(msg.params.errorMessage, /Invalid opcode/);
  });
  const closedPromise = once(session, 'Network.webSocketClosed').then(([msg]) => {
    assert.strictEqual(msg.params.requestId, requestId);
  });

  const socket = new WebSocket(url);
  socket.addEventListener('error', () => {});

  await Promise.all([createdPromise, frameErrorPromise, closedPromise]);
  server.close();
}

async function testFailedHandshake() {
  const server = http.createServer((req, res) => {
    res.writeHead(403, { 'content-type': 'text/plain' });
    res.end('Forbidden');
  });

  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();
  const url = `ws://127.0.0.1:${port}/forbidden`;

  let handshakeResponseFired = false;
  const onHandshakeResponse = () => { handshakeResponseFired = true; };
  session.on('Network.webSocketHandshakeResponseReceived', onHandshakeResponse);

  let requestId;
  const createdPromise = once(session, 'Network.webSocketCreated').then(([msg]) => {
    requestId = msg.params.requestId;
  });
  const handshakeReqPromise = once(session, 'Network.webSocketWillSendHandshakeRequest').then(([msg]) => {
    assert.strictEqual(msg.params.requestId, requestId);
  });
  const closedPromise = once(session, 'Network.webSocketClosed').then(([msg]) => {
    assert.strictEqual(msg.params.requestId, requestId);
  });

  const socket = new WebSocket(url);
  socket.addEventListener('error', () => {});

  await Promise.all([createdPromise, handshakeReqPromise, closedPromise]);
  session.off('Network.webSocketHandshakeResponseReceived', onHandshakeResponse);
  server.close();

  assert.strictEqual(handshakeResponseFired, false);
}

async function test() {
  await session.post('Network.enable');
  await testFullLifecycleAndFrames();
  await testFrameError();
  await testFailedHandshake();
  session.disconnect();
}

test().then(common.mustCall());
