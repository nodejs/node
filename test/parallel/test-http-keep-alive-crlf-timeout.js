'use strict';

const common = require('../common');
const assert = require('node:assert');
const http = require('node:http');
const net = require('node:net');

// Verify that repeated empty lines (CR LF) sent on an idle keep-alive
// connection do not reset keepAliveTimeout (both on consumed and unconsumed
// sockets), while a real second request starting before keepAliveTimeout
// still clears the keep-alive timer so slow headers are governed by
// headersTimeout.

function testRepeatedCrlfCloses({ unconsumed }) {
  const keepAliveTimeout = common.platformTimeout(200);
  const keepAliveTimeoutBuffer = common.platformTimeout(100);
  const crlfInterval = Math.max(
    20,
    Math.floor((keepAliveTimeout + keepAliveTimeoutBuffer) / 4),
  );

  const server = http.createServer({
    keepAliveTimeout,
    keepAliveTimeoutBuffer,
    headersTimeout: 0,
    requestTimeout: 0,
  }, common.mustCall((req, res) => {
    res.end('ok');
  }));

  if (unconsumed) {
    server.on('connection', common.mustCall((socket) => {
      socket.on('data', common.mustCallAtLeast((chunk) => {
        if (chunk.toString() === '\r\n') {
          // Ignored data must neither refresh nor shorten the socket timeout.
          assert.strictEqual(socket.timeout,
                             keepAliveTimeout + keepAliveTimeoutBuffer);
        }
      }));
    }));
  }

  server.listen(0, common.mustCall(() => {
    const client = net.connect(server.address().port, common.mustCall(() => {
      client.write('GET / HTTP/1.1\r\nHost: localhost\r\n\r\n');
    }));

    let response = '';
    let interval = null;
    let crlfsSent = 0;

    client.setEncoding('utf8');
    client.on('data', common.mustCallAtLeast((chunk) => {
      response += chunk;
      if (interval === null && response.includes('\r\n\r\nok')) {
        interval = setInterval(() => {
          if (!client.destroyed && client.writable) {
            crlfsSent++;
            client.write('\r\n');
          }
        }, crlfInterval);
      }
    }));

    client.on('close', common.mustCall(() => {
      clearInterval(interval);
      assert.ok(crlfsSent >= 2, 'Expected at least 2 CRLF chunks, sent ' + crlfsSent);
      server.close();
    }));

    client.on('error', () => {});
  }));
}

function testSlowSecondRequestSucceeds({ unconsumed }) {
  const keepAliveTimeout = common.platformTimeout(200);
  const keepAliveTimeoutBuffer = common.platformTimeout(100);
  const totalKeepAlive = keepAliveTimeout + keepAliveTimeoutBuffer;

  const server = http.createServer({
    keepAliveTimeout,
    keepAliveTimeoutBuffer,
    headersTimeout: common.platformTimeout(5000),
    requestTimeout: common.platformTimeout(10000),
  }, common.mustCall((req, res) => {
    res.end(req.url);
  }, 2));

  if (unconsumed) {
    server.on('connection', common.mustCall((socket) => {
      socket.on('data', () => {});
    }));
  }

  server.listen(0, common.mustCall(() => {
    const client = net.connect(server.address().port, common.mustCall(() => {
      client.write('GET /first HTTP/1.1\r\nHost: localhost\r\n\r\n');
    }));

    let response = '';
    let secondStarted = false;

    client.setEncoding('utf8');
    client.on('data', common.mustCallAtLeast((chunk) => {
      response += chunk;
      if (!secondStarted && response.includes('/first')) {
        secondStarted = true;
        // Start the second request before keepAliveTimeout expires, then pause
        // longer than keepAliveTimeout + keepAliveTimeoutBuffer before
        // completing its headers.
        setTimeout(() => {
          client.write('GET /second HTTP/1.1\r\n');
          setTimeout(() => {
            client.write('Host: localhost\r\nConnection: close\r\n\r\n');
          }, totalKeepAlive + common.platformTimeout(150));
        }, Math.floor(totalKeepAlive / 4));
      }
    }));

    client.on('end', common.mustCall(() => {
      assert.ok(response.includes('/second'));
      server.close();
    }));
  }));
}

function testSlowRequestBodySucceeds({ unconsumed }) {
  const keepAliveTimeout = common.platformTimeout(200);
  const keepAliveTimeoutBuffer = common.platformTimeout(100);
  const totalKeepAlive = keepAliveTimeout + keepAliveTimeoutBuffer;

  const server = http.createServer({
    keepAliveTimeout,
    keepAliveTimeoutBuffer,
    headersTimeout: 0,
    requestTimeout: 0,
  }, common.mustCall((req, res) => {
    // Completing the response must not prevent body chunks from refreshing
    // the socket timeout while the request is still in progress.
    res.end('ok');
    let body = '';
    req.setEncoding('utf8');
    req.on('data', (chunk) => { body += chunk; });
    req.on('end', common.mustCall(() => {
      assert.strictEqual(body, 'xxx');
    }));
  }));

  if (unconsumed) {
    server.on('connection', common.mustCall((socket) => {
      socket.on('data', () => {});
    }));
  }

  server.listen(0, common.mustCall(() => {
    const client = net.connect(server.address().port, common.mustCall(() => {
      client.write('POST / HTTP/1.1\r\nHost: localhost\r\nContent-Length: 3\r\n\r\n');
    }));
    let interval;
    client.once('data', common.mustCall(() => {
      let chunks = 0;
      interval = setInterval(() => {
        client.write('x');
        if (++chunks === 3) {
          clearInterval(interval);
        }
      }, Math.floor(totalKeepAlive / 2));
    }));
    client.on('close', common.mustCall(() => {
      clearInterval(interval);
      server.close();
    }));
  }));
}

testRepeatedCrlfCloses({ unconsumed: false });
testRepeatedCrlfCloses({ unconsumed: true });
testSlowSecondRequestSucceeds({ unconsumed: false });
testSlowSecondRequestSucceeds({ unconsumed: true });
testSlowRequestBodySucceeds({ unconsumed: false });
testSlowRequestBodySucceeds({ unconsumed: true });
