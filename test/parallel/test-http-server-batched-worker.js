'use strict';
const common = require('../common');
const assert = require('assert');
const http = require('http');
const net = require('net');
const {
  Worker, isMainThread, parentPort, workerData,
} = require('worker_threads');

// A worker thread ends while its batched server still listens and has
// connections open, one of them with a request in flight.

if (!isMainThread) {
  const server = http.createServer({ batched: true }, (req, res) => {
    if (req.url === '/pending') {
      parentPort.postMessage('pending');
    } else {
      res.end('ok');
    }
  });
  // Every connection gets a timer.
  if (workerData.timeout) server.setTimeout(60_000);
  server.listen(0, '127.0.0.1', () => {
    parentPort.postMessage(server.address().port);
  });
  return;
}

function connect(port, path) {
  const socket = net.connect(port, '127.0.0.1');
  socket.on('error', () => {});
  socket.on('close', common.mustCall());
  socket.write(`GET ${path} HTTP/1.1\r\nHost: x\r\n\r\n`);
  return socket;
}

for (const timeout of [true, false]) {
  const worker = new Worker(__filename, {
    stderr: true,
    workerData: { timeout },
  });
  worker.once('message', common.mustCall((port) => {
    const idle = connect(port, '/');
    idle.once('data', common.mustCall((chunk) => {
      assert.match(`${chunk}`, /^HTTP\/1\.1 200 OK\r\n/);
      connect(port, '/pending').on('data', common.mustNotCall());
    }));
    worker.once('message', common.mustCall((message) => {
      assert.strictEqual(message, 'pending');
      worker.terminate().then(common.mustCall());
    }));
  }));
  worker.on('exit', common.mustCall());
}
