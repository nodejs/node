'use strict';
const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

// A CONNECT request follows a request whose response is sent later, and the
// 'connect' listener starts TLS on the socket. The earlier response has to be
// on the wire in full before TLS owns the socket.

const assert = require('assert');
const http = require('http');
const https = require('https');
const net = require('net');
const tls = require('tls');
const { duplexPair } = require('stream');
const fixtures = require('../common/fixtures');

const options = {
  key: fixtures.readKey('agent1-key.pem'),
  cert: fixtures.readKey('agent1-cert.pem'),
};
const body = 'x'.repeat(1024 * 1024);
const established = 'HTTP/1.1 200 Connection Established\r\n\r\n';

function test(server, connect) {
  const tunnel = tls.createServer(options, common.mustCall((socket) => {
    socket.end(body);
  }));

  server.on('request', common.mustCall((req, res) => {
    setTimeout(() => res.end(body), common.platformTimeout(50));
  }));

  server.on('connect', common.mustCall((req, socket, head) => {
    socket.write(established);
    socket.unshift(head);
    tunnel.emit('connection', socket);
  }));

  server.listen(0, common.mustCall(() => {
    const client = connect(server.address().port);
    client.write('GET / HTTP/1.1\r\nHost: a\r\n\r\n' +
                 'CONNECT a:443 HTTP/1.1\r\nHost: a\r\n\r\n');

    // The handshake of the tunnel begins before the response has arrived.
    const [inner, outer] = duplexPair();
    outer.pipe(client);

    let plain = Buffer.alloc(0);
    const onData = common.mustCallAtLeast((chunk) => {
      plain = Buffer.concat([plain, chunk]);
      const index = plain.indexOf(established);
      if (index === -1) return;
      assert(plain.latin1Slice(0, index).endsWith(`\r\n\r\n${body}`));
      client.off('data', onData);
      outer.write(plain.subarray(index + established.length));
      client.pipe(outer);
    });
    client.on('data', onData);

    const secure = tls.connect({ socket: inner, rejectUnauthorized: false });
    let received = '';
    secure.setEncoding('latin1');
    secure.on('data', (chunk) => received += chunk);
    secure.on('end', common.mustCall(() => {
      assert.strictEqual(received, body);
      client.destroy();
      server.close();
    }));
  }));
}

test(http.createServer(), (port) => net.connect(port));
test(https.createServer(options),
     (port) => tls.connect({ port, rejectUnauthorized: false }));
