'use strict';
const common = require('../common');
if (!common.hasCrypto) common.skip('missing crypto');

const assert = require('assert');
const https = require('https');
const tls = require('tls');
const fixtures = require('../common/fixtures');
const {
  Worker, isMainThread, parentPort, workerData,
} = require('worker_threads');

// The last message of a TLS handshake and a request reach the server in the
// same turn of the event loop. The connection is secure for its listeners
// before the request is handled, as with https.Server.

if (!isMainThread) {
  const { port, sent } = workerData;
  const socket = tls.connect({
    port,
    host: '127.0.0.1',
    rejectUnauthorized: false,
  });
  let received = '';
  socket.setEncoding('latin1');
  socket.on('data', (chunk) => { received += chunk; });
  socket.on('close', () => parentPort.postMessage(received));
  // Sent right after the handshake.
  socket.write('GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n', () => {
    Atomics.store(sent, 0, 1);
    Atomics.notify(sent, 0);
  });
  return;
}

common.expectWarning('ExperimentalWarning',
                     'https.createServer() batched option is an ' +
                     'experimental feature and might change at any time');

const events = [];
const server = https.createServer({
  batched: true,
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
}, common.mustCall((req, res) => {
  events.push('request');
  res.end('ok');
}));
server.on('secureConnection', common.mustCall(() => {
  events.push('secureConnection');
}));

const sent = new Int32Array(new SharedArrayBuffer(4));
// The first key log lines follow the answer of the server to the client:
// this thread reads nothing more until the client has sent its request.
server.on('keylog', common.mustCallAtLeast(() => {
  Atomics.wait(sent, 0, 0);
}));

server.listen(0, '127.0.0.1', common.mustCall(() => {
  const worker = new Worker(__filename, {
    workerData: { port: server.address().port, sent },
  });
  worker.once('message', common.mustCall((received) => {
    assert.match(received, /^HTTP\/1\.1 200 OK\r\n.*\r\n\r\nok$/s);
    assert.deepStrictEqual(events, ['secureConnection', 'request']);
    server.close();
  }));
}));
