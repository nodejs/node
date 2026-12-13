'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const fixtures = require('../common/fixtures');
const https = require('https');
const tls = require('tls');

// Input that is not HTTP should not be reported as a client error if the
// socket was already destroyed in a 'secureConnection' listener.

const server = https.createServer({
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
}, common.mustNotCall());

server.on('secureConnection', (socket) => socket.destroy());
server.on('clientError', common.mustNotCall());

server.listen(0, '127.0.0.1', common.mustCall(() => {
  const client = tls.connect({
    host: '127.0.0.1',
    port: server.address().port,
    rejectUnauthorized: false,
  }, () => client.end('invalid\r\n\r\n'));

  client.on('error', () => {});
  client.on('close', common.mustCall(() => server.close()));
}));
