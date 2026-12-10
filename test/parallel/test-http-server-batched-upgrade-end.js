'use strict';
const common = require('../common');
const assert = require('assert');
const http = require('http');
const net = require('net');
const {
  Worker, isMainThread, parentPort, workerData,
} = require('worker_threads');

// A client sends an upgrade request and ends its side before the server
// reads anything. The upgrade still takes place, and the server can answer
// after it has seen the end of the stream.

if (!isMainThread) {
  const { port, request, sent } = workerData;
  const socket = net.connect(port, '127.0.0.1');
  let received = '';
  socket.setEncoding('latin1');
  socket.on('data', (chunk) => { received += chunk; });
  socket.on('close', () => parentPort.postMessage(received));
  socket.end(request, () => {
    // The request and the FIN are on their way.
    Atomics.store(sent, 0, 1);
    Atomics.notify(sent, 0);
  });
  return;
}

common.expectWarning('ExperimentalWarning',
                     'http.createServer() batched option is an experimental ' +
                     'feature and might change at any time');

async function upgrade(request) {
  const server = http.createServer({ batched: true }, common.mustNotCall());
  server.on('upgrade', common.mustCall((req, stream) => {
    let body = '';
    req.setEncoding('latin1');
    req.on('data', (chunk) => { body += chunk; });
    req.on('end', common.mustCall(() => {
      stream.on('end', common.mustCall(() => {
        stream.end('HTTP/1.1 101 Switching Protocols\r\nUpgrade: echo\r\n' +
                   `Connection: Upgrade\r\n\r\n${body.length}`);
      }));
      stream.resume();
    }));
  }));
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const sent = new Int32Array(new SharedArrayBuffer(4));
  const worker = new Worker(__filename, {
    workerData: { port: server.address().port, request, sent },
  });
  const received = new Promise((resolve) => worker.once('message', resolve));
  // This thread reads nothing until the client is done sending.
  Atomics.wait(sent, 0, 0);
  const text = await received;
  await new Promise((resolve) => server.close(resolve));
  return text;
}

(async () => {
  const head = 'Host: x\r\nUpgrade: echo\r\nConnection: Upgrade\r\n';
  const answer = (length) => new RegExp(
    `^HTTP/1\\.1 101 Switching Protocols\\r\\n.*\\r\\n\\r\\n${length}$`, 's');
  assert.match(await upgrade(`GET / HTTP/1.1\r\n${head}\r\n`), answer(0));

  // With a request body the connection is not handed over as a net.Socket.
  const post = (length) => `POST / HTTP/1.1\r\n${head}` +
    `Content-Length: ${length}\r\n\r\n${'a'.repeat(length)}`;
  assert.match(await upgrade(post(5)), answer(5));

  // A request that fills the read buffer of the server exactly: the end of
  // the stream is read along with it.
  const length = 64 * 1024 - post(10000).length + 10000;
  assert.strictEqual(post(length).length, 64 * 1024);
  assert.match(await upgrade(post(length)), answer(length));
})().then(common.mustCall());
