'use strict';

const common = require('../common');

if (!common.hasCrypto) {
  common.skip('missing crypto');
}

const { createServer } = require('https');
const { connect } = require('tls');

const fixtures = require('../common/fixtures');

// closeAllConnections() destroys sockets that were passed to 'upgrade'
// listeners.

const server = createServer({
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
}, common.mustNotCall());

server.on('upgrade', common.mustCall((req, socket) => {
  socket.on('close', common.mustCall());

  server.close(common.mustSucceed());
  server.closeAllConnections();
}));

server.listen(0, common.mustCall(() => {
  const client = connect({
    port: server.address().port,
    rejectUnauthorized: false,
  }, common.mustCall(() => {
    client.write('GET / HTTP/1.1\r\n' +
                 'Host: localhost\r\n' +
                 'Connection: Upgrade\r\n' +
                 'Upgrade: test\r\n\r\n');
  }));
  client.resume();
  client.on('error', () => {});
  client.on('close', common.mustCall());
}));
