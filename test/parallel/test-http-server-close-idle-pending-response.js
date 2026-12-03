'use strict';

// Test that server.close() (which calls closeIdleConnections()) does not
// destroy a connection whose response has been ended but has not yet been
// fully written to the socket. Such a response has `finished` set, but is
// not `writableFinished`; destroying the socket would drop the queued data
// and truncate the response.

const common = require('../common');
const assert = require('assert');
const { createServer, get } = require('http');

// Larger than the socket buffers, so that part of the body is still queued in
// Node when end() returns.
const size = 32 * 1024 * 1024;

const server = createServer(common.mustCall((req, res) => {
  // Wait for the request to be fully received, so that the connection is
  // idle as far as the parser is concerned and the sweep considers it.
  req.resume();
  req.on('end', common.mustCall(() => {
    res.writeHead(200, { 'Content-Length': size });
    res.end(Buffer.alloc(size), common.mustCall());
    assert.strictEqual(res.finished, true);
    assert.strictEqual(res.writableFinished, false);
    // Part of the body is still queued in Node, not yet handed to the socket.
    assert.ok(res.socket.writableLength > 0);

    // The response is still being written, so this must leave the connection
    // alone and wait for it.
    server.close(common.mustCall());
  }));
}));

server.listen(0, common.mustCall(() => {
  // No keep-alive agent: once the response is complete the client closes the
  // connection, so server.close() finishes without waiting for an idle
  // keep-alive connection to time out.
  get({ port: server.address().port, agent: false }, common.mustCall((res) => {
    assert.strictEqual(res.statusCode, 200);
    let received = 0;
    res.on('data', (chunk) => {
      received += chunk.length;
    });
    res.on('error', common.mustNotCall());
    res.on('end', common.mustCall(() => {
      assert.strictEqual(received, size);
    }));
  }));
}));
