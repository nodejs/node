'use strict';

// Once the underlying stream has been destroyed, 'close' and 'tlsClientError'
// listeners must get null from the TLS getters, like on any closed socket.

const common = require('../common');

if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const fixtures = require('../common/fixtures');
const net = require('net');
const tls = require('tls');
const { duplexPair } = require('stream');

const key = fixtures.readKey('agent1-key.pem');
const cert = fixtures.readKey('agent1-cert.pem');

function assertClosed(socket) {
  assert.strictEqual(socket.getProtocol(), null);
  assert.strictEqual(socket.getEphemeralKeyInfo(), null);
  assert.strictEqual(socket.getNegotiatedGroup(), null);
}

function createServer() {
  const server = tls.createServer({ key, cert }, common.mustNotCall());
  server.on('tlsClientError', common.mustCall((err, socket) => {
    assert.strictEqual(err.code, 'ECONNRESET');
    assertClosed(socket);
  }));
  return server;
}

// Server on a Duplex.
{
  const [stream] = duplexPair();
  createServer().emit('connection', stream);
  stream.destroy();
}

// Server on a net.Socket.
{
  const server = createServer();
  server.on('connection', common.mustCall((raw) => {
    raw.destroy();
    server.close();
  }));
  server.listen(0, common.mustCall(() => {
    net.connect(server.address().port).on('error', () => {}).resume();
  }));
}

// Client on a Duplex.
{
  const [stream] = duplexPair();
  const client = tls.connect({ socket: stream });
  client.on('close', common.mustCall(() => assertClosed(client)));
  stream.destroy();
}
