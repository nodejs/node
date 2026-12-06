'use strict';
const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const dc = require('diagnostics_channel');
const fixtures = require('../common/fixtures');
const net = require('net');
const tls = require('tls');

const options = {
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
};

// A handshake that fails because the peers share no group publishes on the
// error channel of both sides, and not on the handshake channels.
{
  const onServerHandshake = common.mustNotCall();
  const onClientHandshake = common.mustNotCall();
  let serverSocket;
  const onServerError = common.mustCall(({ socket, error }) => {
    assert(socket instanceof tls.TLSSocket);
    assert(error instanceof Error);
    serverSocket = socket;
  });
  const onClientError = common.mustCall(({ socket, error }) => {
    assert.strictEqual(socket, client);
    assert(error instanceof Error);
  });
  dc.subscribe('tls.server.handshake', onServerHandshake);
  dc.subscribe('tls.client.handshake', onClientHandshake);
  dc.subscribe('tls.server.handshake.error', onServerError);
  dc.subscribe('tls.client.handshake.error', onClientError);

  const server = tls.createServer({
    ...options,
    minVersion: 'TLSv1.3',
    ecdhCurve: 'P-384',
  }, common.mustNotCall());
  server.on('tlsClientError', common.mustCall((err, socket) => {
    assert.strictEqual(socket, serverSocket);
  }));

  let client;
  server.listen(0, common.mustCall(() => {
    client = tls.connect({
      port: server.address().port,
      rejectUnauthorized: false,
      minVersion: 'TLSv1.3',
      ecdhCurve: 'P-256',
    }, common.mustNotCall());
    client.on('error', common.mustCall());
    client.on('close', common.mustCall(() => {
      dc.unsubscribe('tls.server.handshake', onServerHandshake);
      dc.unsubscribe('tls.client.handshake', onClientHandshake);
      dc.unsubscribe('tls.server.handshake.error', onServerError);
      dc.unsubscribe('tls.client.handshake.error', onClientError);
      server.close();
      testTimeout();
    }));
  }));
}

// A handshake timeout publishes on the server error channel.
function testTimeout() {
  const onServerError = common.mustCall(({ socket, error }) => {
    assert(socket instanceof tls.TLSSocket);
    assert.strictEqual(error.code, 'ERR_TLS_HANDSHAKE_TIMEOUT');
  });
  dc.subscribe('tls.server.handshake.error', onServerError);

  const server = tls.createServer({
    ...options,
    handshakeTimeout: common.platformTimeout(50),
  }, common.mustNotCall());
  server.on('tlsClientError', common.mustCall((err) => {
    assert.strictEqual(err.code, 'ERR_TLS_HANDSHAKE_TIMEOUT');
    dc.unsubscribe('tls.server.handshake.error', onServerError);
    server.close();
    raw.destroy();
  }));

  let raw;
  server.listen(0, common.mustCall(() => {
    raw = net.connect(server.address().port);
  }));
}
