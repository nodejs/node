'use strict';

const common = require('../common');

if (!common.hasCrypto) {
  common.skip('missing crypto');
}

const assert = require('assert');
const tls = require('tls');
const fixtures = require('../common/fixtures');

const options = {
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
};

// Open connections are destroyed when the timeout expires.
const server = tls.createServer(options, common.mustCall((socket) => {
  socket.on('close', common.mustCall());
  const ret = server.close({ timeout: common.platformTimeout(100) },
                           common.mustSucceed());
  assert.strictEqual(ret, server);
}));

server.listen(0, common.mustCall(() => {
  const client = tls.connect({
    port: server.address().port,
    rejectUnauthorized: false,
  });
  client.resume();
  client.on('error', () => {});
  client.on('close', common.mustCall());
}));
