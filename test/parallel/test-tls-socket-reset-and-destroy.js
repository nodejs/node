'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('node:assert');
const net = require('node:net');
const { PassThrough } = require('node:stream');
const tls = require('node:tls');
const fixtures = require('../common/fixtures');

const credentials = {
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
};
const host = '127.0.0.1';

// Exercise both a TLS-owned TCP handle and a TLS socket wrapped around an
// existing net.Socket. Wait for application data so both handshakes are done.
for (const wrap of [false, true]) {
  const server = tls.createServer(credentials, common.mustCall((peer) => {
    peer.on('error', common.expectsError({ code: 'ECONNRESET' }));
    peer.on('close', common.mustCall((hadError) => {
      assert.strictEqual(hadError, true);
      server.close();
    }));
    peer.write('ready');
  }));

  server.on('close', common.mustCall());
  server.listen(0, host, common.mustCall(() => {
    const port = server.address().port;
    const options = { host, port, rejectUnauthorized: false };

    function connect() {
      const client = tls.connect(options);
      client.on('error', common.mustNotCall());
      client.on('close', common.mustCall((hadError) => {
        assert.strictEqual(hadError, false);
      }));
      client.once('data', common.mustCall(() => {
        assert.strictEqual(client.resetAndDestroy(), client);
        assert.strictEqual(client.destroyed, true);
      }));
    }

    if (wrap) {
      const socket = net.connect(port, host, common.mustCall(connect));
      socket.on('close', common.mustCall());
      options.socket = socket;
    } else {
      connect();
    }
  }));
}

{
  const server = tls.createServer(credentials, common.mustCall((peer) => {
    peer.on('error', common.mustNotCall());
    peer.on('close', common.mustCall((hadError) => {
      assert.strictEqual(hadError, false);
      server.close();
    }));
    peer.once('data', common.mustCall(() => {
      assert.strictEqual(peer.resetAndDestroy(), peer);
    }));
  }));

  server.on('close', common.mustCall());
  server.listen(0, host, common.mustCall(() => {
    const client = tls.connect({
      host,
      port: server.address().port,
      rejectUnauthorized: false,
    }, common.mustCall(() => client.write('ready')));
    client.on('error', common.expectsError({ code: 'ECONNRESET' }));
    client.on('close', common.mustCall((hadError) => {
      assert.strictEqual(hadError, true);
    }));
  }));
}

{
  // With TLS 1.2, the server has completed its handshake before the client
  // receives the server's Finished message and emits 'secureConnect'.
  const maxVersion = 'TLSv1.2';
  const server = tls.createServer({ ...credentials, maxVersion }, common.mustCall((peer) => {
    peer.on('error', common.expectsError({ code: 'ECONNRESET' }));
    peer.on('close', common.mustCall());
    server.close();
  }));

  server.on('close', common.mustCall());
  server.listen(0, host, common.mustCall(() => {
    const client = tls.connect({
      host,
      port: server.address().port,
      rejectUnauthorized: false,
      maxVersion,
    }, common.mustCall(() => {
      assert.strictEqual(client.resetAndDestroy(), client);
    }));
    client.on('error', common.mustNotCall());
    client.on('close', common.mustCall((hadError) => {
      assert.strictEqual(hadError, false);
    }));
  }));
}

{
  const server = tls.createServer(credentials, common.mustCall((peer) => {
    peer.on('close', common.mustCall());
    peer.write('ready');
    peer.resume();
    server.close();
  }));

  server.on('close', common.mustCall());
  server.listen(0, host, common.mustCall(() => {
    const client = tls.connect({
      host,
      port: server.address().port,
      rejectUnauthorized: false,
    });
    client.on('error', common.expectsError({ syscall: 'reset' }));
    client.on('close', common.mustCall(() => {
      assert.strictEqual(client.destroyed, true);
    }));
    client.once('data', common.mustCall(() => {
      // Run outside OpenSSL's read callback so end() starts TCP shutdown
      // synchronously. As for a plain TCP socket, reset must still close it.
      setImmediate(common.mustCall(() => {
        client.end();
        assert.strictEqual(client.resetAndDestroy(), client);
      }));
    }));
  }));
}

{
  const transport = new PassThrough();
  const socket = new tls.TLSSocket(transport);
  assert.throws(() => socket.resetAndDestroy(), {
    code: 'ERR_INVALID_HANDLE_TYPE',
  });
  assert.strictEqual(socket.destroyed, false);
  socket.on('close', common.mustCall());
  socket.destroy();
}
