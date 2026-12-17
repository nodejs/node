'use strict';

const common = require('../common');
const assert = require('node:assert');
const net = require('node:net');
const { Worker, parentPort, workerData } = require('node:worker_threads');

if (workerData?.role === 'server') {
  parentPort.once('message', common.mustCall(({ server }) => {
    assert.ok(server instanceof net.Server);
    assert.strictEqual(server.maxConnections, 0);

    server.on('connection', common.mustNotCall());
    server.once('drop', common.mustCall(() => {
      server.close();
      parentPort.postMessage('dropped');
    }));
    parentPort.postMessage('ready');
  }));
  return;
}

const worker = new Worker(__filename, { workerData: { role: 'server' } });
worker.on('exit', common.mustCall((code) => {
  assert.strictEqual(code, 0);
}));
const server = net.createServer();
server.maxConnections = 0;

server.listen(0, common.mustCall(() => {
  const { port } = server.address();
  worker.postMessage({ server }, [server]);
  assert.strictEqual(server._handle, null);

  worker.once('message', common.mustCall((message) => {
    assert.strictEqual(message, 'ready');
    const client = net.connect(port);
    client.on('error', common.mustCallAtLeast((err) => {
      assert.strictEqual(err.code, 'ECONNRESET');
    }, 0));
    client.on('close', common.mustCall());
    worker.once('message', common.mustCall((message) => {
      assert.strictEqual(message, 'dropped');
    }));
  }));
}));
