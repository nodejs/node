'use strict';

const common = require('../common');
const assert = require('assert');
const http = require('http');
const net = require('net');

const server = http.createServer(common.mustCall((req, res) => {
  res.setHeader('x-path', req.url);
  res.end();
}, 3));

function checkBusy(socket) {
  const req = http.get({ createConnection: () => socket }, common.mustNotCall());
  req.on('error', common.expectsError({ code: 'ERR_INVALID_STATE' }));
  req.on('close', common.mustCall());
}

function testAgent(socket) {
  // The agent takes over the socket before the first request emits 'free'.
  const agent = new http.Agent({ keepAlive: true, maxSockets: 1 });
  agent.createConnection = () => socket;
  http.get({ agent }, common.mustCall((res) => {
    res.resume();
    res.on('end', common.mustCall(() => checkBusy(socket)));
  }));
  http.get({ agent, path: '/queued' }, common.mustCall((res) => {
    assert.strictEqual(res.headers['x-path'], '/queued');
    res.resume();
    res.on('end', common.mustCall(() => {
      agent.destroy();
      server.close();
    }));
  }));
}

server.listen(0, '127.0.0.1', common.mustCall(() => {
  const socket = net.connect(server.address().port, '127.0.0.1');
  const options = { createConnection: () => socket, headers: { Connection: 'keep-alive' } };
  http.get(options, common.mustCall((res) => {
    res.resume();
    res.on('end', common.mustCall(() => testAgent(socket)));
  }));
  checkBusy(socket);
}));
