'use strict';
// Test that a response that is destroyed while it is queued behind an earlier
// pipelined response closes the connection when its turn comes. Previously, the
// connection was left open and the responses behind it were never sent, or, if
// end() was called after destroy(), were sent in its place.

const common = require('../common');
const assert = require('assert');
const http = require('http');
const net = require('net');

function test(destroyResponse) {
  let first;

  const server = http.createServer(common.mustCall((req, res) => {
    if (req.url === '/1') {
      first = res;
    } else if (req.url === '/2') {
      assert.strictEqual(res.socket, null);
      destroyResponse(res);
    } else {
      res.on('close', common.mustCall());
      res.end('third');
      // Both responses are queued now, let the first one finish.
      setImmediate(() => first.end('first'));
    }
  }, 3));

  server.listen(0, common.mustCall(() => {
    const client = net.connect(server.address().port);
    let received = '';

    client.setEncoding('latin1');
    client.on('data', (chunk) => { received += chunk; });
    client.on('close', common.mustCall(() => {
      assert.strictEqual(received.match(/HTTP\/1\.1 200 OK/g).length, 1);
      assert.match(received, /\r\n\r\nfirst$/);
      server.close();
    }));

    client.write(
      'GET /1 HTTP/1.1\r\nHost: localhost\r\n\r\n' +
      'GET /2 HTTP/1.1\r\nHost: localhost\r\n\r\n' +
      'GET /3 HTTP/1.1\r\nHost: localhost\r\n\r\n',
    );
  }));
}

test((res) => res.destroy());

test((res) => res.destroy(new Error('boom')));

test((res) => {
  res.write('second');
  res.destroy();
});

test((res) => {
  res.destroy();
  res.end('second');
});
