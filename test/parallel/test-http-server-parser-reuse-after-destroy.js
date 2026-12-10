'use strict';

const common = require('../common');
const assert = require('assert');
const http = require('http');
const net = require('net');

let first = true;
const server = http.createServer(common.mustCall((req, res) => {
  if (first) {
    first = false;
    req.socket.on('close', common.mustCall(requestAgain));
    req.socket.destroy();
    return;
  }

  res.end('ok');
}, 2));

function requestAgain() {
  http.get({
    host: '127.0.0.1',
    port: server.address().port,
  }, common.mustCall((res) => {
    res.setEncoding('utf8');
    let data = '';
    res.on('data', (chunk) => data += chunk);
    res.on('end', common.mustCall(() => {
      assert.strictEqual(data, 'ok');
      server.close();
    }));
  }));
}

server.listen(0, '127.0.0.1', common.mustCall(() => {
  const client = net.connect(server.address().port, '127.0.0.1', () => {
    client.end(
      'GET /first HTTP/1.1\r\nHost: localhost\r\n\r\n' +
      'GET /second HTTP/1.1\r\nHost: localhost\r\n\r\n',
    );
  });

  client.on('error', () => {});
}));
