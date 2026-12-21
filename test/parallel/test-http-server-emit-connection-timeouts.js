'use strict';

const common = require('../common');
const assert = require('assert');
const { createServer } = require('http');
const net = require('net');

// This test validates that headersTimeout and requestTimeout are enforced
// for connections passed to a server that never called listen(), using
// server.emit('connection', socket). The HTTP server is never closed, so
// the test also checks that the connections checker does not keep the
// event loop alive.

const timeout = common.platformTimeout(1000);
const expected = 'HTTP/1.1 408 Request Timeout\r\nConnection: close\r\n\r\n';

function runCase(options, partialRequest, onRequest) {
  const httpServer = createServer({
    keepAliveTimeout: 0,
    connectionsCheckingInterval: timeout / 4,
    ...options,
  }, onRequest);

  const netServer = net.createServer(common.mustCall((socket) => {
    httpServer.emit('connection', socket);
  }));

  netServer.listen(0, common.mustCall(() => {
    const client = net.connect(netServer.address().port);
    let response = '';

    client.setEncoding('utf8');
    client.on('data', (chunk) => {
      response += chunk;
    });
    client.on('error', () => {
      // Ignore errors like 'write EPIPE' that might occur while the request
      // is sent.
    });
    client.on('close', common.mustCall(() => {
      assert.strictEqual(response, expected);
      netServer.close();
    }));

    client.write(partialRequest);
  }));
}

// headersTimeout: the request headers are never completed.
runCase(
  { headersTimeout: timeout, requestTimeout: 0 },
  'GET / HTTP/1.1\r\nHost: localhost\r\n',
  common.mustNotCall(),
);

// requestTimeout: the headers are complete but the body is never completed.
runCase(
  { headersTimeout: 0, requestTimeout: timeout },
  'POST / HTTP/1.1\r\nHost: localhost\r\nContent-Length: 20\r\n\r\n1234',
  common.mustCall(),
);
