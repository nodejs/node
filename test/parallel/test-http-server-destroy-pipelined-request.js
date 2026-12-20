'use strict';

const common = require('../common');
const http = require('http');
const net = require('net');

function run(request, event) {
  const server = http.createServer(common.mustCall((req) => {
    req.socket.destroy();
  }, 1));

  server.on(event, common.mustNotCall());

  server.listen(0, '127.0.0.1', common.mustCall(() => {
    const client = net.connect(server.address().port, '127.0.0.1', () => {
      client.end(
        'GET /first HTTP/1.1\r\nHost: localhost\r\n\r\n' +
        request,
      );
    });

    client.on('error', () => {});
    client.on('close', common.mustCall(() => server.close()));
  }));
}

run(
  'GET /second HTTP/1.1\r\n' +
  'Host: localhost\r\n' +
  'Connection: Upgrade\r\n' +
  'Upgrade: test\r\n\r\n',
  'upgrade',
);
run('CONNECT localhost:80 HTTP/1.1\r\nHost: localhost\r\n\r\n', 'connect');
run('invalid\r\n\r\n', 'clientError');
