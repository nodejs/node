// Flags: --expose-internals
'use strict';

const common = require('../common');
const assert = require('assert');
const net = require('net');
const { getAbortAlgorithmCount } = require('internal/abort_controller');

// A closed socket must not stay registered on the signal.
const server = net.createServer((socket) => {
  socket.on('error', () => {});
  socket.resume();
});

function checkCleanup(signal, socket, callback) {
  socket.on('close', common.mustCall(() => {
    // The stream implementation removes its own listener on 'close' as well.
    setImmediate(common.mustCall(() => {
      assert.strictEqual(getAbortAlgorithmCount(signal), 0);
      callback();
    }));
  }));
}

function testConnected(callback) {
  const { signal } = new AbortController();
  const socket = net.connect({ port: server.address().port, host: '127.0.0.1', signal });
  checkCleanup(signal, socket, callback);
  socket.on('connect', common.mustCall(() => {
    assert.notStrictEqual(getAbortAlgorithmCount(signal), 0);
    socket.destroy();
  }));
}

function testDestroyedImmediately(callback) {
  const { signal } = new AbortController();
  const socket = net.connect({ port: server.address().port, host: '127.0.0.1', signal });
  checkCleanup(signal, socket, callback);
  socket.destroy();
}

// An aborted socket can be connected again to a host with several addresses.
function testReconnectAfterAbort(callback) {
  const controller = new AbortController();
  const options = {
    port: server.address().port,
    host: 'example.org',
    autoSelectFamily: true,
    lookup: common.mustCall((hostname, options, cb) => {
      process.nextTick(cb, null, [
        { address: '127.0.0.1', family: 4 },
        { address: '::1', family: 6 },
      ]);
    }, 2),
  };
  const socket = net.connect({ ...options, signal: controller.signal });
  socket.on('error', common.mustCall((err) => {
    assert.strictEqual(err.name, 'AbortError');
  }));
  socket.once('connect', common.mustCall(() => controller.abort()));
  socket.once('close', common.mustCall(() => {
    socket.connect(options, common.mustCall(() => {
      socket.destroy();
      callback();
    }));
  }));
}

server.listen(0, '127.0.0.1', common.mustCall(() => {
  // Without a connection, the process ends and the missing calls are reported.
  server.unref();
  testConnected(common.mustCall(() => {
    testDestroyedImmediately(common.mustCall(() => {
      testReconnectAfterAbort(common.mustCall(() => server.close()));
    }));
  }));
}));
