'use strict';

// TLS over TLS: ending the inner socket while its handshake completes defers
// the shutdown. It must not be replayed if the outer socket got closed first.

const common = require('../common');

if (!common.hasCrypto)
  common.skip('missing crypto');

const fixtures = require('../common/fixtures');
const net = require('net');
const tls = require('tls');

const key = fixtures.readKey('agent1-key.pem');
const cert = fixtures.readKey('agent1-cert.pem');

let raw;
let outer;

const innerServer = tls.createServer({ key, cert }, common.mustCall((inner) => {
  inner.on('close', common.mustCall());
  inner.end();
  raw.destroy();
  outer.destroy();
}));

const outerServer = tls.createServer({ key, cert }, common.mustCall((socket) => {
  outer = socket;
  innerServer.emit('connection', socket);
}));

const server = net.createServer(common.mustCall((socket) => {
  raw = socket;
  outerServer.emit('connection', socket);
  server.close();
}));

server.listen(0, common.mustCall(() => {
  const socket = tls.connect({
    port: server.address().port,
    rejectUnauthorized: false,
  }, common.mustCall(() => {
    tls.connect({ socket, rejectUnauthorized: false })
      .on('error', () => {})
      .on('close', common.mustCall())
      .resume();
  }));
  socket.on('error', () => {});
}));
