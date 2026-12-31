'use strict';
const common = require('../common');

// This test ensures that Node.js doesn't crash with an AssertionError at
// `ServerResponse.resOnFinish` because of an out-of-order 'finish' bug in
// pipelining.
// https://github.com/nodejs/node/issues/2639

const http = require('http');
const net = require('net');

const COUNT = 10;

let handled = 0;
const server = http
  .createServer(
    common.mustCall((req, res) => {
      // Close the server once every request has been dispatched, we have only
      // one TCP connection anyway. A request that arrives behind a response in
      // flight after `server.close()` is not processed.
      if (++handled === COUNT) {
        server.close();
      }
      res.writeHead(200);
      res.write('data');

      setTimeout(function() {
        res.end();
      }, (Math.random() * 100) | 0);
    }, COUNT)
  )
  .listen(0, function() {
    const s = net.connect(this.address().port);

    const big = 'GET / HTTP/1.1\r\nHost: example.com\r\n\r\n'.repeat(COUNT - 1) +
                'GET / HTTP/1.1\r\nHost: example.com\r\nConnection: close\r\n\r\n';

    s.write(big);
    s.resume();
  });
