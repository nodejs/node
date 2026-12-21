'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const fixtures = require('../common/fixtures');
const http2 = require('http2');
const { duplexPair } = require('stream');
const tls = require('tls');

// With a TLS socket on top of a JS stream, all the frames of a read are
// processed before any 'stream' listener runs: the session is already
// destroyed by the GOAWAY when streams 1 and 3 would be emitted, so neither
// of them must reach the 'stream' listener.

// HEADERS for streams 1 and 3, then an error GOAWAY.
const input = Buffer.concat([
  Buffer.from('PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n'),
  Buffer.from('000000040000000000', 'hex'),
  Buffer.from('000006010500000001828784010161', 'hex'),
  Buffer.from('000006010500000003828784010161', 'hex'),
  Buffer.from('0000080700000000000000000100000001', 'hex'),
]);

const server = http2.createSecureServer({
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
});

server.on('session', common.mustCall());

server.on('stream', common.mustNotCall());

const [clientSide, serverSide] = duplexPair();
server.emit('connection', serverSide);

const client = tls.connect({
  socket: clientSide,
  rejectUnauthorized: false,
  ALPNProtocols: ['h2'],
}, () => client.end(input));

client.resume();
