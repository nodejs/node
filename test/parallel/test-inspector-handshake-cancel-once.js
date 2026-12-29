'use strict';
const common = require('../common');

common.skipIfInspectorDisabled();

const assert = require('assert');
const inspector = require('inspector');
const net = require('net');

// A rejected handshake must produce a single error response and the
// remaining pipelined data must be ignored.

inspector.open(0, '127.0.0.1');
const { port, pathname } = new URL(inspector.url());

const get = (path, host = '127.0.0.1') =>
  `GET ${path} HTTP/1.1\r\nHost: ${host}\r\n\r\n`;
const upgrade = `GET ${pathname} HTTP/1.1\r\nHost: 127.0.0.1\r\n` +
  'Upgrade: websocket\r\nConnection: Upgrade\r\n' +
  'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n' +
  'Sec-WebSocket-Version: 13\r\n\r\n';
const garbage = '\x01garbage';

const payloads = [
  get('/', 'example.com') + garbage,
  get('/json') + garbage,
  get('/unknown') + get('/unknown'),
  get('/unknown') + upgrade,
  // Upgrade rejected because the target does not exist.
  upgrade.replace(pathname, '/does-not-exist') + get('/unknown'),
  upgrade.replace(pathname, '/does-not-exist') + garbage,
];

function send(payload) {
  return new Promise((resolve, reject) => {
    let response = '';
    const socket = net.connect(Number(port), '127.0.0.1', () => {
      socket.write(payload);
    });
    socket.setEncoding('latin1');
    socket.on('data', (chunk) => { response += chunk; });
    socket.on('error', (err) => {
      if (err.code !== 'ECONNRESET') reject(err);
    });
    socket.on('close', () => resolve(response));
  });
}

(async () => {
  // Repeat, as a duplicate response is not guaranteed on every run.
  for (let i = 0; i < 20; i++) {
    const responses = await Promise.all(payloads.map(send));
    for (const response of responses) {
      assert.match(response, /^HTTP\/1\.0 400 Bad Request/);
      assert.strictEqual(response.match(/HTTP\/1\.[01] /g).length, 1,
                         response);
    }
  }
  inspector.close();
})().then(common.mustCall());
