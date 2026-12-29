'use strict';
const common = require('../common');
if (!common.hasCrypto) common.skip('missing crypto');

// After an autoSelectFamily fallback, `ssl` must refer to the new TLSWrap,
// otherwise it is never destroyed.
// Refs: https://github.com/nodejs/node/issues/68683

const assert = require('assert');
const net = require('net');
const tls = require('tls');

const server = net.createServer((socket) => {
  socket.on('error', () => {});
  socket.resume();
});

server.listen(0, '127.0.0.1', common.mustCall(() => {
  const socket = tls.connect({
    host: 'example.org',
    port: server.address().port,
    autoSelectFamily: true,
    // Nothing listens on ::1, so the first attempt always fails.
    lookup: (hostname, options, callback) => callback(null, [
      { address: '::1', family: 6 },
      { address: '127.0.0.1', family: 4 },
    ]),
  });

  socket.on('connect', common.mustCall(() => {
    assert.ok(socket.ssl);
    assert.strictEqual(socket.ssl, socket._handle);
    socket.destroy();
    server.close();
  }));
}));
