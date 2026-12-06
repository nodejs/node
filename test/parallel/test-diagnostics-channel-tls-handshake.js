'use strict';
const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const dc = require('diagnostics_channel');
const fixtures = require('../common/fixtures');
const tls = require('tls');

const options = {
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
};

// The handshake channels are published once per side, before the 'secure'
// events, and the socket getters already report the handshake results.
{
  let serverSocket;
  let clientSocket;

  const onServerHandshake = common.mustCall(({ socket }) => {
    assert(socket instanceof tls.TLSSocket);
    assert.strictEqual(socket.getProtocol(), 'TLSv1.3');
    assert.strictEqual(socket.servername, 'agent1');
    serverSocket = socket;
  });
  const onClientHandshake = common.mustCall(({ socket }) => {
    assert(socket instanceof tls.TLSSocket);
    assert.strictEqual(socket.getProtocol(), 'TLSv1.3');
    // Certificate verification runs after the handshake channel.
    assert.strictEqual(socket.authorized, false);
    assert.strictEqual(socket.authorizationError, null);
    clientSocket = socket;
  });
  dc.subscribe('tls.server.handshake', onServerHandshake);
  dc.subscribe('tls.client.handshake', onClientHandshake);

  const server = tls.createServer(options, common.mustCall((socket) => {
    assert.strictEqual(socket, serverSocket);
    socket.end();
  }));

  server.listen(0, common.mustCall(() => {
    const client = tls.connect({
      port: server.address().port,
      servername: 'agent1',
      rejectUnauthorized: false,
    }, common.mustCall(() => {
      assert.strictEqual(client, clientSocket);
      client.resume();
      client.on('end', common.mustCall(() => {
        dc.unsubscribe('tls.server.handshake', onServerHandshake);
        dc.unsubscribe('tls.client.handshake', onClientHandshake);
        server.close();
        testReject();
      }));
    }));
  }));
}

// A subscriber can reject a connection by destroying the socket, in which case
// the connection is never handed to the application. On a server, the error
// passed to destroy() is emitted as 'tlsClientError'.
function testReject() {
  const rejection = new Error('rejected by subscriber');
  const onServerHandshake = common.mustCall(({ socket }) => {
    socket.destroy(rejection);
  });
  dc.subscribe('tls.server.handshake', onServerHandshake);

  const server = tls.createServer(options, common.mustNotCall());
  server.on('tlsClientError', common.mustCall((err) => {
    assert.strictEqual(err, rejection);
  }));

  server.listen(0, common.mustCall(() => {
    const client = tls.connect({
      port: server.address().port,
      rejectUnauthorized: false,
    });
    client.on('error', () => {});
    client.on('close', common.mustCall(() => {
      dc.unsubscribe('tls.server.handshake', onServerHandshake);
      server.close();
      testClientReject();
    }));
  }));
}

// On a client, the error passed to destroy() is emitted as 'error'.
function testClientReject() {
  const rejection = new Error('rejected by subscriber');
  const onClientHandshake = common.mustCall(({ socket }) => {
    socket.destroy(rejection);
  });
  dc.subscribe('tls.client.handshake', onClientHandshake);

  const server = tls.createServer(options);
  server.on('tlsClientError', () => {});

  server.listen(0, common.mustCall(() => {
    const client = tls.connect({
      port: server.address().port,
      rejectUnauthorized: false,
    }, common.mustNotCall());
    client.on('error', common.mustCall((err) => {
      assert.strictEqual(err, rejection);
    }));
    client.on('close', common.mustCall(() => {
      dc.unsubscribe('tls.client.handshake', onClientHandshake);
      server.close();
    }));
  }));
}
