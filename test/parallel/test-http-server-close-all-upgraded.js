'use strict';

const common = require('../common');
const { createServer } = require('http');
const net = require('net');

// closeAllConnections() destroys sockets that were passed to 'upgrade' and
// 'connect' listeners.

function test(eventName, request) {
  const server = createServer(common.mustNotCall());

  server.on(eventName, common.mustCall((req, socket) => {
    socket.on('close', common.mustCall());

    server.close(common.mustSucceed());
    server.closeAllConnections();
  }));

  server.listen(0, common.mustCall(() => {
    const client = net.connect(server.address().port, common.mustCall(() => {
      client.write(request);
    }));
    client.resume();
    client.on('error', () => {});
    client.on('close', common.mustCall());
  }));
}

test('upgrade',
     'GET / HTTP/1.1\r\n' +
     'Host: localhost\r\n' +
     'Connection: Upgrade\r\n' +
     'Upgrade: test\r\n\r\n');

test('connect',
     'CONNECT example.com:443 HTTP/1.1\r\n' +
     'Host: example.com:443\r\n\r\n');

// An upgrade request whose body is still being received.
test('upgrade',
     'POST / HTTP/1.1\r\n' +
     'Host: localhost\r\n' +
     'Connection: Upgrade\r\n' +
     'Upgrade: test\r\n' +
     'Content-Length: 10\r\n\r\n');
