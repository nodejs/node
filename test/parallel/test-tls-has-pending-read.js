'use strict';

const common = require('../common');
if (!common.hasCrypto) {
  common.skip('missing crypto');
}

const assert = require('assert');
const tls = require('tls');
const { duplexPair } = require('stream');
const fixtures = require('../common/fixtures');

// Streams without a native pending-read probe must default to false.
{
  const [clientSide, serverSide] = duplexPair();
  const socket = new tls.TLSSocket(clientSide);
  assert.strictEqual(socket._handle.hasPendingRead(), false);

  // IsClosing() may destroy the TLS context while returning false.
  const handle = socket._handle;
  handle._parent.isClosing = common.mustCall(() => {
    handle.destroySSL();
    return false;
  });
  assert.strictEqual(handle.hasPendingRead(), false);

  socket.destroy();
  serverSide.destroy();
}

let serverSocket;
const server = tls.createServer({
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
  maxVersion: 'TLSv1.2',
}, common.mustCall((socket) => {
  serverSocket = socket;
  socket.write('ready');
}));

server.listen(0, '127.0.0.1', common.mustCall(() => {
  const socket = tls.connect({
    host: '127.0.0.1',
    port: server.address().port,
    rejectUnauthorized: false,
    maxVersion: 'TLSv1.2',
  });

  socket.once('data', common.mustCall((data) => {
    assert.strictEqual(data.toString(), 'ready');
    assert.strictEqual(socket._handle.hasPendingRead(), false);

    // Neither TLS layer has buffered input. Data arriving before the next
    // poll must still be detected through the underlying TCP stream.
    const nested = new tls.TLSSocket(socket);
    const handle = nested._handle;
    assert.strictEqual(handle.hasPendingRead(), false);
    serverSocket.write('pending');

    const deadline = Date.now() + common.platformTimeout(5000);
    while (!socket._handle.hasPendingRead()) {
      assert.ok(Date.now() < deadline, 'timed out waiting for pending data');
    }
    assert.strictEqual(handle.hasPendingRead(), true);

    nested.on('close', common.mustCall(() => {
      assert.strictEqual(handle.hasPendingRead(), false);
    }));
    nested.destroy();
    serverSocket.destroy();
    server.close();
  }));
}));

// ClearOut() still has cleartext to emit while an onread buffer is filled.
{
  const message = Buffer.from('abcdefghijklmnopqrstuvwxyz012345');
  const buffer = Buffer.alloc(8);
  const server = tls.createServer({
    key: fixtures.readKey('agent1-key.pem'),
    cert: fixtures.readKey('agent1-cert.pem'),
    maxVersion: 'TLSv1.2',
  }, common.mustCall((socket) => {
    socket.write(message);
  }));

  server.listen(0, '127.0.0.1', common.mustCall(() => {
    let received = 0;
    const client = tls.connect({
      host: '127.0.0.1',
      port: server.address().port,
      rejectUnauthorized: false,
      maxVersion: 'TLSv1.2',
      onread: {
        buffer,
        callback: common.mustCall((nread, chunk) => {
          assert.strictEqual(nread, buffer.length);
          assert.strictEqual(chunk, buffer);
          assert.deepStrictEqual(chunk,
                                 message.subarray(received, received + nread));
          received += nread;
          assert.strictEqual(client._handle.hasPendingRead(),
                             received < message.length);

          if (received === message.length) {
            client.end();
            server.close();
          }
        }, message.length / buffer.length),
      },
    });
    client.on('data', common.mustNotCall());
    client.on('end', common.mustCall(() => {
      assert.strictEqual(received, message.length);
    }));
  }));
}
