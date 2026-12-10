'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const fixtures = require('../common/fixtures');
const http2 = require('http2');
const tls = require('tls');

// HEADERS without END_STREAM, trailing HEADERS, then an error GOAWAY.
const preface = Buffer.from('PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n');
const settings = Buffer.from('000000040000000000', 'hex');
const request = Buffer.from('000006010400000001828784010161', 'hex');
const trailers = Buffer.from('0000070105000000010003782d740131', 'hex');
const goaway = Buffer.from('0000080700000000000000000100000001', 'hex');

const server = http2.createSecureServer({
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
});

let socket;
server.on('secureConnection', (s) => {
  socket = s;
});
server.on('session', common.mustCall((s) => {
  s.on('close', common.mustCall());
}));
server.on('stream', common.mustCall((stream) => {
  socket.destroy();
}));

server.listen(0, '127.0.0.1', common.mustCall(() => {
  const client = tls.connect({
    host: '127.0.0.1',
    port: server.address().port,
    rejectUnauthorized: false,
    ALPNProtocols: ['h2'],
  }, () => client.end(Buffer.concat([
    preface, settings, request, trailers, goaway,
  ])));

  client.on('error', () => {});
  client.on('close', common.mustCall(() => server.close()));
}));
