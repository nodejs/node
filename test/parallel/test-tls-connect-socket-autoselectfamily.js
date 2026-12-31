'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
if (!common.hasIPv6)
  common.skip('missing IPv6');

const assert = require('assert');
const net = require('net');
const tls = require('tls');
const { createMockedLookup } = require('../common/dns');
const fixtures = require('../common/fixtures');

const server = tls.createServer({
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
}, common.mustCall((peer) => {
  peer.end();
}));

server.listen(0, '127.0.0.1', common.mustCall(() => {
  const port = server.address().port;
  const socket = net.connect({
    host: 'agent1',
    port,
    lookup: createMockedLookup('::1', '127.0.0.1'),
    autoSelectFamily: true,
    autoSelectFamilyAttemptTimeout: common.defaultAutoSelectFamilyAttemptTimeout,
  });
  socket.on('connectionAttemptFailed', common.mustCall((address, attemptedPort, family, error) => {
    assert.strictEqual(address, '::1');
    assert.strictEqual(attemptedPort, port);
    assert.strictEqual(family, 6);
    assert.strictEqual(error.code, 'ECONNREFUSED');
  }));
  const client = tls.connect({
    socket,
    servername: 'agent1',
    ca: fixtures.readKey('ca1-cert.pem'),
  }, common.mustCall(() => {
    assert.strictEqual(client.authorized, true);
    assert.deepStrictEqual(socket.autoSelectFamilyAttemptedAddresses,
                           [`::1:${port}`, `127.0.0.1:${port}`]);
    client.end();
  }));
  client.on('close', common.mustCall(() => server.close()));
}));
