'use strict';

const common = require('../common');
const assert = require('assert');
const http = require('http');
const net = require('net');

// A request whose socket is destroyed before its body was fully received
// must not be reported as complete.
{
  const server = http.createServer(common.mustCall((req) => {
    req.on('end', common.mustNotCall());
    req.on('aborted', common.mustCall());
    req.on('error', common.mustCall((err) => {
      assert.strictEqual(err.code, 'ECONNRESET');
    }));
    req.on('close', common.mustCall(() => {
      assert.strictEqual(req.complete, false);
    }));
    req.socket.destroy();
  }));

  server.listen(0, '127.0.0.1', common.mustCall(() => {
    const client = net.connect(server.address().port, '127.0.0.1', () => {
      client.write(
        'POST / HTTP/1.1\r\n' +
        'Host: localhost\r\n' +
        'Content-Length: 10\r\n' +
        '\r\n' +
        'hello',
      );
    });

    client.on('error', () => {});
    client.on('close', common.mustCall(() => server.close()));
  }));
}

// The socket is destroyed by a 'data' listener of the first request, while
// the parser still has the next request to go through.
function run(request, event) {
  let client;
  const server = http.createServer(common.mustCall((req) => {
    req.once('data', common.mustCall(() => {
      req.on('data', common.mustCall(() => req.socket.destroy()));
      client.write('world' + request);
    }));
  }, 1));

  if (event)
    server.on(event, common.mustNotCall());

  server.listen(0, '127.0.0.1', common.mustCall(() => {
    client = net.connect(server.address().port, '127.0.0.1', () => {
      client.write(
        'POST /first HTTP/1.1\r\n' +
        'Host: localhost\r\n' +
        'Content-Length: 10\r\n' +
        '\r\n' +
        'hello',
      );
    });

    client.on('error', () => {});
    client.on('close', common.mustCall(() => server.close()));
  }));
}

run('GET /second HTTP/1.1\r\nHost: localhost\r\n\r\n');
run(
  'GET /second HTTP/1.1\r\n' +
  'Host: localhost\r\n' +
  'Connection: Upgrade\r\n' +
  'Upgrade: test\r\n\r\n',
  'upgrade',
);
run('CONNECT localhost:80 HTTP/1.1\r\nHost: localhost\r\n\r\n', 'connect');
run('invalid\r\n\r\n', 'clientError');
