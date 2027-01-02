'use strict';

const common = require('../common');
const assert = require('node:assert');
const http = require('node:http');

// Regression test: when maxSockets is saturated and a queued request receives
// a socket directly on the agent's 'free' event (without going through
// keepSocketAlive() / reuseSocket()), responseKeepAlive() has already cleared
// the socket timeout to 0. The agent must restore `agent.options.timeout` on
// queued handover so the queued request does not hang indefinitely, while
// still respecting explicit per-request timeouts.

// 1. Queued handover restores agent.options.timeout and times out if the
//    server stalls mid-body (both keepAlive: true and keepAlive: false).
function testQueuedHandoverRestoresAgentTimeout(keepAlive, next) {
  const timeout = common.platformTimeout(300);
  let reqCount = 0;
  let stalledRes;

  const server = http.createServer(common.mustCall((req, res) => {
    reqCount++;
    if (reqCount === 1) {
      res.end('first');
      return;
    }
    // Send headers and partial body, then stall indefinitely.
    stalledRes = res;
    res.writeHead(200);
    res.write('partial');
  }, 2));

  server.listen(0, common.mustCall(() => {
    const agent = new http.Agent({
      keepAlive,
      maxSockets: 1,
      timeout,
    });
    const { port } = server.address();

    let firstSocket;
    const req1 = http.get({ port, agent }, common.mustCall((res1) => {
      res1.resume();
    }));
    req1.on('socket', common.mustCall((s) => {
      firstSocket = s;
      assert.strictEqual(s.timeout, timeout);
    }));

    const req2 = http.get({ port, agent }, common.mustCall((res2) => {
      res2.resume();
    }));

    // Verify req2 is queued waiting for the single socket.
    const requestQueues = Object.values(agent.requests);
    assert.strictEqual(requestQueues.length, 1);
    assert.strictEqual(requestQueues[0].length, 1);
    assert.strictEqual(requestQueues[0][0], req2);

    req2.on('socket', common.mustCall((s) => {
      assert.strictEqual(s, firstSocket);
      assert.strictEqual(s.timeout, timeout);
    }));

    req2.on('timeout', common.mustCall(() => {
      req2.destroy();
      stalledRes?.destroy();
      agent.destroy();
      server.close(next);
    }));
    req2.on('error', () => {});
  }));
}

// 2. Queued handover respects explicit per-request `timeout` option, including
//    when it equals agent.options.timeout, differs from it, or is 0.
function testQueuedHandoverPerRequestTimeoutOption(reqTimeout, expectedTimeout, next) {
  const agentTimeout = common.platformTimeout(500);
  const server = http.createServer(common.mustCall((req, res) => {
    res.end('ok');
  }, 2));

  server.listen(0, common.mustCall(() => {
    const agent = new http.Agent({
      keepAlive: true,
      maxSockets: 1,
      timeout: agentTimeout,
    });
    const { port } = server.address();

    let firstSocket;
    const req1 = http.get({ port, agent }, common.mustCall((res1) => {
      res1.resume();
    }));
    req1.on('socket', common.mustCall((s) => {
      firstSocket = s;
    }));

    const req2 = http.get({
      port,
      agent,
      timeout: reqTimeout,
    }, common.mustCall((res2) => {
      res2.resume();
      res2.on('end', common.mustCall(() => {
        agent.destroy();
        server.close(next);
      }));
    }));

    assert.strictEqual(Object.values(agent.requests)[0][0], req2);

    req2.on('socket', common.mustCall((s) => {
      assert.strictEqual(s, firstSocket);
      assert.strictEqual(s.timeout, expectedTimeout);
    }));
  }));
}

// 3. Queued handover preserves req.setTimeout() called while queued.
function testQueuedHandoverReqSetTimeout(next) {
  const agentTimeout = common.platformTimeout(5000);
  const customReqTimeout = common.platformTimeout(100);
  let reqCount = 0;
  let stalledRes;

  const server = http.createServer(common.mustCall((req, res) => {
    reqCount++;
    if (reqCount === 1) {
      res.end('first');
      return;
    }
    stalledRes = res;
    res.writeHead(200);
    res.write('partial');
  }, 2));

  server.listen(0, common.mustCall(() => {
    const agent = new http.Agent({
      keepAlive: true,
      maxSockets: 1,
      timeout: agentTimeout,
    });
    const { port } = server.address();

    let firstSocket;
    const req1 = http.get({ port, agent }, common.mustCall((res1) => {
      res1.resume();
    }));
    req1.on('socket', common.mustCall((s) => {
      firstSocket = s;
    }));

    const req2 = http.get({ port, agent });
    assert.strictEqual(Object.values(agent.requests)[0][0], req2);

    req2.setTimeout(customReqTimeout, common.mustCall(() => {
      assert.strictEqual(req2.socket.timeout, customReqTimeout);
      req2.destroy();
      stalledRes?.destroy();
      agent.destroy();
      server.close(next);
    }));
    req2.on('error', () => {});
    req2.on('socket', common.mustCall((s) => {
      assert.strictEqual(s, firstSocket);
      assert.strictEqual(s.timeout, customReqTimeout);
    }));
  }));
}

// 4. Queued handover preserves req.clearTimeout() called while queued.
function testQueuedHandoverReqClearTimeout(next) {
  const agentTimeout = common.platformTimeout(500);
  const server = http.createServer(common.mustCall((req, res) => {
    res.end('ok');
  }, 2));

  server.listen(0, common.mustCall(() => {
    const agent = new http.Agent({
      keepAlive: true,
      maxSockets: 1,
      timeout: agentTimeout,
    });
    const { port } = server.address();

    let firstSocket;
    const req1 = http.get({ port, agent }, common.mustCall((res1) => {
      res1.resume();
    }));
    req1.on('socket', common.mustCall((s) => {
      firstSocket = s;
    }));

    const req2 = http.get({ port, agent }, common.mustCall((res2) => {
      res2.resume();
      res2.on('end', common.mustCall(() => {
        agent.destroy();
        server.close(next);
      }));
    }));
    assert.strictEqual(Object.values(agent.requests)[0][0], req2);

    req2.clearTimeout();
    req2.on('socket', common.mustCall((s) => {
      assert.strictEqual(s, firstSocket);
      assert.strictEqual(s.timeout, 0);
    }));
  }));
}

// 5. https.Agent inherits the queued handover timeout fix.
function testHttpsAgentQueuedHandover(next) {
  if (!common.hasCrypto) {
    next();
    return;
  }

  const https = require('node:https');
  const fixtures = require('../common/fixtures');
  const timeout = common.platformTimeout(300);
  let reqCount = 0;
  let stalledRes;

  const server = https.createServer({
    key: fixtures.readKey('agent1-key.pem'),
    cert: fixtures.readKey('agent1-cert.pem'),
  }, common.mustCall((req, res) => {
    reqCount++;
    if (reqCount === 1) {
      res.end('first');
      return;
    }
    stalledRes = res;
    res.writeHead(200);
    res.write('partial');
  }, 2));

  server.listen(0, common.mustCall(() => {
    const agent = new https.Agent({
      keepAlive: true,
      maxSockets: 1,
      timeout,
      rejectUnauthorized: false,
    });
    const { port } = server.address();

    let firstSocket;
    const req1 = https.get({ port, agent }, common.mustCall((res1) => {
      res1.resume();
    }));
    req1.on('socket', common.mustCall((s) => {
      firstSocket = s;
      assert.strictEqual(s.timeout, timeout);
    }));

    const req2 = https.get({ port, agent }, common.mustCall((res2) => {
      res2.resume();
    }));
    assert.strictEqual(Object.values(agent.requests)[0][0], req2);

    req2.on('socket', common.mustCall((s) => {
      assert.strictEqual(s, firstSocket);
      assert.strictEqual(s.timeout, timeout);
    }));

    req2.on('timeout', common.mustCall(() => {
      req2.destroy();
      stalledRes?.destroy();
      agent.destroy();
      server.close(next);
    }));
    req2.on('error', () => {});
  }));
}

// 6. Queued request receiving a replacement socket via removeSocket() ->
//    createSocket() -> socket.emit('free') preserves agent.options.timeout.
function testQueuedReplacementSocketPreservesAgentTimeout(next) {
  const timeout = common.platformTimeout(300);
  let reqCount = 0;
  let stalledRes;

  const server = http.createServer(common.mustCall((req, res) => {
    reqCount++;
    if (reqCount === 1) {
      // Force the first connection to close so removeSocket() opens a new one
      // for the queued second request and hands it over via socket.emit('free').
      res.setHeader('Connection', 'close');
      res.end('first');
      return;
    }
    stalledRes = res;
    res.writeHead(200);
    res.write('partial');
  }, 2));

  server.listen(0, common.mustCall(() => {
    const agent = new http.Agent({
      keepAlive: true,
      maxSockets: 1,
      timeout,
    });
    const { port } = server.address();

    let firstSocket;
    const req1 = http.get({ port, agent }, common.mustCall((res1) => {
      res1.resume();
    }));
    req1.on('socket', common.mustCall((s) => {
      firstSocket = s;
    }));

    const req2 = http.get({ port, agent }, common.mustCall((res2) => {
      res2.resume();
    }));
    assert.strictEqual(Object.values(agent.requests)[0][0], req2);

    req2.on('socket', common.mustCall((s) => {
      assert.notStrictEqual(s, firstSocket);
      assert.strictEqual(s.timeout, timeout);
    }));

    req2.on('timeout', common.mustCall(() => {
      req2.destroy();
      stalledRes?.destroy();
      agent.destroy();
      server.close(next);
    }));
    req2.on('error', () => {});
  }));
}

// 7. Queued handover on an agent without a configured timeout leaves
//    socket.timeout untouched.
function testQueuedHandoverWithoutAgentTimeout(next) {
  const server = http.createServer(common.mustCall((req, res) => {
    res.end('ok');
  }, 2));

  server.listen(0, common.mustCall(() => {
    const agent = new http.Agent({
      keepAlive: true,
      maxSockets: 1,
    });
    const { port } = server.address();

    let firstSocket;
    const req1 = http.get({ port, agent }, common.mustCall((res1) => {
      res1.resume();
    }));
    req1.on('socket', common.mustCall((s) => {
      firstSocket = s;
    }));

    const req2 = http.get({ port, agent }, common.mustCall((res2) => {
      res2.resume();
      res2.on('end', common.mustCall(() => {
        agent.destroy();
        server.close(next);
      }));
    }));
    assert.strictEqual(Object.values(agent.requests)[0][0], req2);

    req2.on('socket', common.mustCall((s) => {
      assert.strictEqual(s, firstSocket);
      assert.strictEqual(s.timeout, undefined);
    }));
  }));
}

const cases = [
  (next) => testQueuedHandoverRestoresAgentTimeout(true, next),
  (next) => testQueuedHandoverRestoresAgentTimeout(false, next),
  (next) => testQueuedHandoverPerRequestTimeoutOption(
    common.platformTimeout(500), common.platformTimeout(500), next),
  (next) => testQueuedHandoverPerRequestTimeoutOption(
    common.platformTimeout(200), common.platformTimeout(200), next),
  (next) => testQueuedHandoverPerRequestTimeoutOption(0, 0, next),
  testQueuedHandoverReqSetTimeout,
  testQueuedHandoverReqClearTimeout,
  testHttpsAgentQueuedHandover,
  testQueuedReplacementSocketPreservesAgentTimeout,
  testQueuedHandoverWithoutAgentTimeout,
];

function run(i) {
  if (i < cases.length) {
    cases[i](common.mustCall(() => run(i + 1)));
  }
}

run(0);
