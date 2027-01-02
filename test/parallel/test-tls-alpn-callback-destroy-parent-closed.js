'use strict';

// A TLSSocket may be destroyed from within its ALPNCallback once the stream
// underneath it is gone. The handshake that invoked the callback is still
// running then, so the SSL state it works on has to stay around until it ends.

const common = require('../common');

if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const fixtures = require('../common/fixtures');
const net = require('net');
const tls = require('tls');
const { Duplex } = require('stream');

const key = fixtures.readKey('agent1-key.pem');
const cert = fixtures.readKey('agent1-cert.pem');

function createServer(beforeDestroy) {
  const server = tls.createServer({
    key,
    cert,
    ALPNCallback: common.mustCall(function({ protocols }) {
      this.on('close', common.mustCall(() => {
        assert.strictEqual(this.getProtocol(), null);
      }));
      beforeDestroy?.();
      this.destroy();
      return protocols[0];
    }),
  }, common.mustNotCall());
  server.on('tlsClientError', common.mustCall());
  return server;
}

// The stream is destroyed while the handshake is paused for the SNI lookup.
{
  const server = createServer();
  server.addContext('a.test', { key, cert });

  let hello;
  tls.connect({
    servername: 'a.test',
    ALPNProtocols: ['a'],
    maxVersion: 'TLSv1.2',
    socket: new Duplex({
      read() {},
      write: common.mustCall((chunk) => { hello = chunk; }),
    }),
  }).destroy();

  const stream = new Duplex({
    read() {},
    write(chunk, encoding, callback) { callback(); },
  });
  stream.once('resume', common.mustCall(() => {
    stream.push(hello);
    stream.destroy();
  }));
  server.emit('connection', stream);
}

// The handshake is driven by a native read: the tick queue is processed before
// the callback hands control back to the TLS library.
for (const maxVersion of ['TLSv1.2', 'TLSv1.3']) {
  let raw;
  const tlsServer = createServer(() => raw.destroy());
  const server = net.createServer(common.mustCall((socket) => {
    raw = socket;
    tlsServer.emit('connection', socket);
    server.close();
  }));

  server.listen(0, common.mustCall(() => {
    tls.connect({
      port: server.address().port,
      ALPNProtocols: ['a'],
      rejectUnauthorized: false,
      maxVersion,
    }, common.mustNotCall()).on('error', common.mustCall());
  }));
}
