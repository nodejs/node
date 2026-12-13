'use strict';

const common = require('../common');
const assert = require('node:assert');
const http = require('node:http');
const net = require('node:net');

// Verify that destroying the socket while handling a 1xx informational
// response stops parsing the current buffer so no subsequent response or
// upgrade event is dispatched on the destroyed socket.
// Refs: https://github.com/nodejs/node/issues/68210

function runCase({ payload, event, destroyReq, onUpgrade }) {
  const server = net.createServer(common.mustCall((sock) => {
    sock.once('data', common.mustCall(() => {
      sock.end(payload);
    }));
  }));

  server.listen(0, common.mustCall(() => {
    const req = http.request({ port: server.address().port }, common.mustNotCall('response should not be emitted'));

    if (onUpgrade) {
      req.on('upgrade', common.mustNotCall('upgrade should not be emitted'));
    }

    if (event === 'continue') {
      req.on('information', common.mustNotCall('information should not be emitted after destroy in continue'));
    }

    req.on(event, common.mustCall(() => {
      if (destroyReq) {
        req.destroy();
      } else {
        req.socket.destroy();
      }
    }));

    req.on('error', common.mustCall((err) => {
      assert.strictEqual(err.code, 'ECONNRESET');
    }));

    req.on('close', common.mustCall(() => {
      server.close();
    }));

    req.end();
  }));
}

// 100 Continue followed by complete 200 OK in the same chunk.
runCase({
  payload:
    'HTTP/1.1 100 Continue\r\n\r\n' +
    'HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nhi',
  event: 'continue',
  destroyReq: false,
});

// 100 Continue followed by incomplete 200 OK in the same chunk.
runCase({
  payload:
    'HTTP/1.1 100 Continue\r\n\r\n' +
    'HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nhi',
  event: 'continue',
  destroyReq: false,
});

// 103 Early Hints followed by 200 OK in the same chunk.
runCase({
  payload:
    'HTTP/1.1 103 Early Hints\r\nLink: </style.css>; rel=preload; as=style\r\n\r\n' +
    'HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nhi',
  event: 'information',
  destroyReq: false,
});

// 100 Continue followed by 101 Switching Protocols in the same chunk.
runCase({
  payload:
    'HTTP/1.1 100 Continue\r\n\r\n' +
    'HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n',
  event: 'continue',
  destroyReq: false,
  onUpgrade: true,
});

// 100 Continue destroying via req.destroy() instead of req.socket.destroy().
runCase({
  payload:
    'HTTP/1.1 100 Continue\r\n\r\n' +
    'HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nhi',
  event: 'continue',
  destroyReq: true,
});
