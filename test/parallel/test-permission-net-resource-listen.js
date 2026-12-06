// Flags: --permission-audit
'use strict';

const common = require('../common');

const assert = require('assert');
const dc = require('diagnostics_channel');
const net = require('net');
const {
  Worker,
  isMainThread,
  parentPort,
  workerData,
} = require('worker_threads');

// listen() reports the address and port of a handle bound on another thread
// or adopted from a file descriptor.

const resources = [];
dc.subscribe('node:permission-model:net', ({ resource }) => {
  resources.push(resource);
});

if (workerData?.role === 'server') {
  parentPort.on('message', common.mustCall(({ bound }) => {
    resources.length = 0;
    const server = net.createServer();
    server.listen(bound, common.mustCall(() => {
      assert.deepStrictEqual(resources, ['127.0.0.1:0']);
      server.close();
      parentPort.close();
    }));
  }));
  return;
}

if (!isMainThread) {
  common.skip('This test only works on a main thread');
}

{
  const worker = new Worker(__filename, { workerData: { role: 'server' } });
  const bound = new net.BoundSocket({ host: '127.0.0.1', port: 0 });
  worker.postMessage({ bound }, [bound]);
  worker.on('exit', common.mustCall((code) => assert.strictEqual(code, 0)));
}

// The requested port is unknown for a file descriptor: the actual one is
// reported.
if (!common.isWindows) {
  const bound = new net.BoundSocket({ host: '127.0.0.1', port: 0 });
  const { port } = bound.address();
  const fd = bound.fd();
  resources.length = 0;
  const server = net.createServer();
  server.listen({ fd }, common.mustCall(() => {
    assert.strictEqual(resources.at(-1), `127.0.0.1:${port}`);
    server.close();
    bound.close();
  }));
}
