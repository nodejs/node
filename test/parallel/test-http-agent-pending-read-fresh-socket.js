// Flags: --expose-internals
'use strict';

const common = require('../common');
const assert = require('assert');
const http = require('http');
const Agent = require('internal/http/agent');

const server = http.createServer(common.mustCall((req, res) => {
  res.end();
}, 1));

server.listen(0, common.mustCall(() => {
  const agent = new http.Agent({ keepAlive: true, maxSockets: 1 });
  const options = {
    host: '127.0.0.1',
    port: server.address().port,
    agent,
  };

  // Unread data on a fresh socket belongs to it, e.g. a TLS handshake reply
  // that is read after the socket is handed to the request.
  Agent.hasPendingRead = common.mustCall(() => true);

  const request1 = http.get(options, common.mustCall((response) => {
    assert.strictEqual(request1.reusedSocket, false);
    response.resume();
  }));

  // The queued request gets the socket released by the first one, so it is
  // still checked.
  const request2 = http.get(options, common.mustNotCall());
  request2.on('error', common.mustCall((err) => {
    assert.strictEqual(err.code, 'ECONNRESET');
    assert.strictEqual(request2.reusedSocket, true);
    agent.destroy();
    server.close();
  }));
}));
