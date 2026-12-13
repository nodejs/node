'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const fixtures = require('../common/fixtures');
const http2 = require('http2');
const tls = require('tls');

// HTTP/2 preface, empty SETTINGS, and HEADERS for GET /.
const preface = Buffer.from('PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n');
const settings = Buffer.from('000000040000000000', 'hex');
const request = Buffer.from('000006010500000001828784010161', 'hex');

const server = http2.createSecureServer({
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
}, common.mustNotCall());

server.on('secureConnection', (socket) => socket.destroy());

server.listen(0, '127.0.0.1', common.mustCall(() => {
  const client = tls.connect({
    host: '127.0.0.1',
    port: server.address().port,
    rejectUnauthorized: false,
    ALPNProtocols: ['h2'],
  }, () => client.end(Buffer.concat([preface, settings, request])));

  client.on('error', () => {});
  client.on('close', common.mustCall(() => server.close()));
}));
