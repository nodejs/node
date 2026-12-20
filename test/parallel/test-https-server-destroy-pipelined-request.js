'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const fixtures = require('../common/fixtures');
const https = require('https');
const tls = require('tls');

const server = https.createServer({
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
  minVersion: 'TLSv1.2',
  maxVersion: 'TLSv1.2',
}, common.mustCall((req) => {
  req.socket.destroy();
}, 1));

server.listen(0, '127.0.0.1', common.mustCall(() => {
  const client = tls.connect({
    host: '127.0.0.1',
    port: server.address().port,
    rejectUnauthorized: false,
    minVersion: 'TLSv1.2',
    maxVersion: 'TLSv1.2',
  }, () => {
    client.end(
      'GET /first HTTP/1.1\r\nHost: localhost\r\n\r\n' +
      'GET /second HTTP/1.1\r\nHost: localhost\r\n\r\n',
    );
  });

  client.on('error', () => {});
  client.on('close', common.mustCall(() => server.close()));
}));
