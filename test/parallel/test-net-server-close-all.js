'use strict';

const common = require('../common');
const assert = require('assert');
const net = require('net');

// Calling it on a server without connections is a no-op.
{
  const server = net.createServer(common.mustNotCall());
  assert.strictEqual(server.closeAllConnections(), undefined);
  server.listen(0, common.mustCall(() => {
    server.closeAllConnections();
    assert.strictEqual(server.listening, true);
    server.close(common.mustSucceed());
  }));
}

// All open connections are destroyed, which lets the server close.
{
  const kClients = 3;
  let accepted = 0;

  const server = net.createServer(common.mustCall((socket) => {
    socket.on('close', common.mustCall());

    if (++accepted !== kClients) {
      return;
    }

    server.close(common.mustSucceed(() => {
      server.getConnections(common.mustSucceed((count) => {
        assert.strictEqual(count, 0);
      }));
    }));
    server.closeAllConnections();
  }, kClients));

  server.listen(0, common.mustCall(() => {
    for (let i = 0; i < kClients; i++) {
      const client = net.connect(server.address().port);
      client.resume();
      client.on('close', common.mustCall());
    }
  }));
}

// Connections that have already ended are no longer tracked.
{
  const server = net.createServer(common.mustCall((socket) => {
    socket.on('close', common.mustCall(() => {
      server.closeAllConnections();
      server.close(common.mustSucceed());
    }));
    socket.destroy();
  }));

  server.listen(0, common.mustCall(() => {
    const client = net.connect(server.address().port);
    client.resume();
    client.on('close', common.mustCall());
  }));
}

// `server._connections` reflects the number of tracked connections.
{
  const server = net.createServer(common.mustCall((socket) => {
    assert.strictEqual(server._connections, 1);
    socket.on('close', common.mustCall(() => {
      assert.strictEqual(server._connections, 0);
    }));
    server.close(common.mustSucceed());
    server.closeAllConnections();
  }));

  assert.strictEqual(server._connections, 0);

  // Writes are ignored, and reading it from the prototype does not throw.
  server._connections = 5;
  assert.strictEqual(server._connections, 0);
  assert.strictEqual(net.Server.prototype._connections, 0);

  server.listen(0, common.mustCall(() => {
    const client = net.connect(server.address().port);
    client.resume();
    client.on('close', common.mustCall());
  }));
}
