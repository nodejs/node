'use strict';

// Sockets must be reused, and must not leak, when createConnection() modifies
// the options that the agent key was made from.

const common = require('../common');
const Countdown = require('../common/countdown');
const assert = require('assert');
const http = require('http');

class CustomAgent extends http.Agent {
  createConnection(options, callback) {
    options.host = common.localhostIPv4;
    return super.createConnection(options, callback);
  }
}

const agent = new CustomAgent({ keepAlive: true });
const server = http.createServer(common.mustCall((req, res) => {
  res.end();
}, 2));
// Both requests use the same connection.
server.on('connection', common.mustCall());

const countdown = new Countdown(2, common.mustCall(() => {
  assert.deepStrictEqual(Object.keys(agent.sockets), []);
  assert.strictEqual(Object.values(agent.freeSockets).flat().length, 1);
  agent.destroy();
  server.close();
}));

function request() {
  http.get({
    agent,
    host: 'example.org',
    port: server.address().port,
  }, common.mustCall((res) => {
    res.resume();
    // Wait until the agent has the socket back.
    res.on('end', common.mustCall(() => setImmediate(() => {
      if (countdown.dec() > 0)
        request();
    })));
  }));
}

server.listen(0, common.localhostIPv4, common.mustCall(request));
