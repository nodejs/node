'use strict';

const common = require('../common');
const assert = require('node:assert');
const http = require('node:http');
const net = require('node:net');

{
  let requests = 0;
  const server = http.createServer((req, res) => {
    requests++;
    if (requests === 1) {
      res.socket.end();
    }
  });

  server.listen(0, common.mustCall(() => {
    const client = net.connect(server.address().port, common.mustCall(() => {
      client.write('GET /first HTTP/1.1\r\nHost: localhost\r\n\r\n' +
                   'GET /second HTTP/1.1\r\nHost: localhost\r\n\r\n');
    }));
    client.resume();
    client.on('close', common.mustCall(() => {
      server.close(common.mustCall(() => assert.strictEqual(requests, 1)));
    }));
  }));
}
