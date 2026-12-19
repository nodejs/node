'use strict';

// Calling getEphemeralKeyInfo() on a client before the handshake must not
// read the negotiated group from the missing session.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const net = require('net');
const tls = require('tls');

const server = net.createServer(common.mustCall((socket) => {
  socket.destroy();
}));

server.listen(0, common.mustCall(() => {
  const client = tls.connect({
    port: server.address().port,
    rejectUnauthorized: false,
  });
  client.on('error', () => {});
  client.on('close', common.mustCall(() => server.close()));

  assert.deepStrictEqual({ ...client.getEphemeralKeyInfo() }, {
    type: undefined,
    name: undefined,
    size: undefined,
  });
  assert.strictEqual(client.getNegotiatedGroup(), undefined);
}));
