// Flags: --expose-internals

'use strict';

const common = require('../common');
const { hasMultiLocalhost } = require('../common/net');
const assert = require('assert');
const net = require('net');
const {
  Worker,
  parentPort,
  workerData,
} = require('worker_threads');

if (!hasMultiLocalhost()) {
  common.skip('platform does not support multiple loopback addresses');
}

if (workerData?.role === 'server') {
  parentPort.on('message', common.mustCall(({ server }) => {
    assert.ok(server instanceof net.Server);
    assert.deepStrictEqual(server.blockList.rules, ['Address: IPv4 127.0.0.1']);
    server.on('connection', common.mustCall((socket) => {
      assert.notStrictEqual(socket.remoteAddress, '127.0.0.1');
      socket.on('error', () => {});
      parentPort.postMessage(socket.remoteAddress);
      socket.end();
      server.close(common.mustCall(() => parentPort.close()));
    }));
    parentPort.postMessage('ready');
  }));
  return;
}

const worker = new Worker(__filename, { workerData: { role: 'server' } });
const blockList = new net.BlockList();
blockList.addAddress('127.0.0.1');
const server = net.createServer({ blockList });
let port;
let allowed;

worker.on('message', common.mustCall((message) => {
  if (message === 'ready') {
    const blocked = net.connect({
      host: '127.0.0.1',
      localAddress: '127.0.0.1',
      port,
    });
    blocked.on('error', () => {});
    blocked.on('close', common.mustCall(() => {
      allowed = net.connect({
        host: '127.0.0.1',
        localAddress: '127.0.0.2',
        port,
      });
    }));
    return;
  }

  const remoteAddress = message;
  assert.strictEqual(remoteAddress, '127.0.0.2');
  allowed.destroy();
}, 2));

worker.on('exit', common.mustCall((code) => {
  assert.strictEqual(code, 0);
}));

server.listen(0, '127.0.0.1', common.mustCall(() => {
  port = server.address().port;

  worker.postMessage({ server }, [server]);
}));
