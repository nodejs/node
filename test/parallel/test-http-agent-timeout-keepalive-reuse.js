'use strict';

const common = require('../common');
const assert = require('node:assert');
const http = require('node:http');

// Regression test: when an idle keep-alive socket's timeout is shortened by a
// server `Keep-Alive: timeout=N` header in keepSocketAlive(), reusing that
// socket for a new request must restore `agent.options.timeout` without
// clobbering explicit per-request timeouts or custom reuseSocket() timeouts.

const idleTimeout = common.platformTimeout(400);
const serverHintSeconds = Math.ceil((idleTimeout + 500) / 1000);
const keepAliveBuffer = serverHintSeconds * 1000 - idleTimeout;
const agentTimeout = idleTimeout * 10;

function createKeepAliveServer(handler) {
  const server = http.createServer((req, res) => {
    res.setHeader('Keep-Alive', `timeout=${serverHintSeconds}`);
    handler(req, res);
  });
  server.keepAliveTimeout = serverHintSeconds * 1000 + 10_000;
  return server;
}

// 1. Pooled socket reuse restores agent.options.timeout after Keep-Alive hint
//    and allows a response slower than the server's Keep-Alive hint to succeed.
function testKeepAliveHintDoesNotBleedIntoReusedRequest(next) {
  let reqCount = 0;
  let responseTimer;
  const server = createKeepAliveServer(common.mustCall((req, res) => {
    reqCount++;
    if (reqCount === 1) {
      res.end('first');
      return;
    }
    // Delay longer than the Keep-Alive idle timeout (idleTimeout), but well
    // below agentTimeout.
    responseTimer = setTimeout(() => {
      res.end('second');
    }, idleTimeout * 2);
  }, 2));

  server.listen(0, common.mustCall(() => {
    const agent = new http.Agent({
      keepAlive: true,
      timeout: agentTimeout,
      agentKeepAliveTimeoutBuffer: keepAliveBuffer,
    });
    const { port } = server.address();

    const req1 = http.get({ port, agent }, common.mustCall((res1) => {
      const socket = res1.socket;
      assert.strictEqual(socket.timeout, agentTimeout);
      res1.resume();
      res1.on('end', common.mustCall(() => {
        agent.once('free', common.mustCall(() => {
          setImmediate(common.mustCall(() => {
            // While idle in freeSockets, the server Keep-Alive hint applies.
            assert.strictEqual(socket.timeout, idleTimeout);

            const req2 = http.get({ port, agent }, common.mustCall((res2) => {
              let body = '';
              res2.setEncoding('utf8');
              res2.on('data', (chunk) => { body += chunk; });
              res2.on('end', common.mustCall(() => {
                assert.strictEqual(body, 'second');
                clearTimeout(responseTimer);
                agent.destroy();
                server.close(next);
              }));
            }));

            req2.on('socket', common.mustCall((reusedSocket) => {
              assert.strictEqual(reusedSocket, socket);
              assert.strictEqual(req2.reusedSocket, true);
              assert.strictEqual(reusedSocket.timeout, agentTimeout);
            }));
            req2.on('timeout', common.mustNotCall('reused request must not time out on keep-alive hint'));
          }));
        }));
      }));
    }));
    req1.on('timeout', common.mustNotCall());
  }));
}

// 2. Pooled socket reuse respects explicit per-request `timeout` option,
//    including when it equals agent.options.timeout, differs from it, or is 0.
function testPerRequestTimeoutOptionOnReuse(reqTimeout, expectedTimeout, next) {
  const server = createKeepAliveServer(common.mustCall((req, res) => {
    res.end('ok');
  }, 2));

  server.listen(0, common.mustCall(() => {
    const agent = new http.Agent({
      keepAlive: true,
      timeout: agentTimeout,
      agentKeepAliveTimeoutBuffer: keepAliveBuffer,
    });
    const { port } = server.address();

    http.get({ port, agent }, common.mustCall((res1) => {
      const socket = res1.socket;
      res1.resume();
      res1.on('end', common.mustCall(() => {
        agent.once('free', common.mustCall(() => {
          setImmediate(common.mustCall(() => {
            assert.strictEqual(socket.timeout, idleTimeout);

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

            req2.on('socket', common.mustCall((reusedSocket) => {
              assert.strictEqual(reusedSocket, socket);
              assert.strictEqual(req2.reusedSocket, true);
              assert.strictEqual(reusedSocket.timeout, expectedTimeout);
            }));
          }));
        }));
      }));
    }));
  }));
}

// 3. Pooled socket reuse does not clobber req.setTimeout() or req.clearTimeout().
function testReqSetTimeoutAndClearTimeoutOnReuse(next) {
  const customReqTimeout = common.platformTimeout(100);
  let reqCount = 0;
  let stalledRes;
  const server = createKeepAliveServer(common.mustCall((req, res) => {
    reqCount++;
    if (reqCount === 1 || reqCount === 2) {
      res.end('ok');
      return;
    }
    // Stall request 3 so req.setTimeout() fires.
    stalledRes = res;
    res.writeHead(200);
    res.write('partial');
  }, 3));

  server.listen(0, common.mustCall(() => {
    const agent = new http.Agent({
      keepAlive: true,
      timeout: agentTimeout,
      agentKeepAliveTimeoutBuffer: keepAliveBuffer,
    });
    const { port } = server.address();

    http.get({ port, agent }, common.mustCall((res1) => {
      const socket = res1.socket;
      res1.resume();
      res1.on('end', common.mustCall(() => {
        agent.once('free', common.mustCall(() => {
          setImmediate(common.mustCall(() => {
            assert.strictEqual(socket.timeout, idleTimeout);

            // Request 2 uses req.clearTimeout() -> timeout must become 0.
            const req2 = http.get({ port, agent }, common.mustCall((res2) => {
              res2.resume();
              res2.on('end', common.mustCall(() => {
                agent.once('free', common.mustCall(() => {
                  setImmediate(common.mustCall(() => {
                    assert.strictEqual(socket.timeout, idleTimeout);

                    // Request 3 uses req.setTimeout(customReqTimeout).
                    const req3 = http.get({ port, agent });
                    req3.setTimeout(customReqTimeout, common.mustCall(() => {
                      assert.strictEqual(req3.socket.timeout, customReqTimeout);
                      req3.destroy();
                      stalledRes?.destroy();
                      agent.destroy();
                      server.close(next);
                    }));
                    req3.on('error', () => {});
                    req3.on('socket', common.mustCall((s) => {
                      assert.strictEqual(s, socket);
                      assert.strictEqual(req3.reusedSocket, true);
                      assert.strictEqual(s.timeout, customReqTimeout);
                    }));
                  }));
                }));
              }));
            }));
            req2.clearTimeout();
            req2.on('socket', common.mustCall((s) => {
              assert.strictEqual(s, socket);
              assert.strictEqual(req2.reusedSocket, true);
              assert.strictEqual(s.timeout, 0);
            }));
          }));
        }));
      }));
    }));
  }));
}

// 4. Custom Agent subclass overriding reuseSocket() can still customize timeout.
function testCustomReuseSocketTimeoutPreserved(next) {
  const customReuseTimeout = agentTimeout + 1234;

  class CustomAgent extends http.Agent {
    reuseSocket(socket, req) {
      super.reuseSocket(socket, req);
      socket.setTimeout(customReuseTimeout);
    }
  }

  const server = createKeepAliveServer(common.mustCall((req, res) => {
    res.end('ok');
  }, 2));

  server.listen(0, common.mustCall(() => {
    const agent = new CustomAgent({
      keepAlive: true,
      timeout: agentTimeout,
      agentKeepAliveTimeoutBuffer: keepAliveBuffer,
    });
    const { port } = server.address();

    http.get({ port, agent }, common.mustCall((res1) => {
      const socket = res1.socket;
      res1.resume();
      res1.on('end', common.mustCall(() => {
        agent.once('free', common.mustCall(() => {
          setImmediate(common.mustCall(() => {
            assert.strictEqual(socket.timeout, idleTimeout);

            const req2 = http.get({ port, agent }, common.mustCall((res2) => {
              res2.resume();
              res2.on('end', common.mustCall(() => {
                agent.destroy();
                server.close(next);
              }));
            }));

            req2.on('socket', common.mustCall((reusedSocket) => {
              assert.strictEqual(reusedSocket, socket);
              assert.strictEqual(req2.reusedSocket, true);
              assert.strictEqual(reusedSocket.timeout, customReuseTimeout);
            }));
          }));
        }));
      }));
    }));
  }));
}

// 5. Idle sockets in freeSockets still expire using the Keep-Alive hint timeout
//    if not reused.
function testIdleSocketStillExpiresOnKeepAliveHint(next) {
  const server = createKeepAliveServer(common.mustCall((req, res) => {
    res.end('ok');
  }, 1));

  server.listen(0, common.mustCall(() => {
    const agent = new http.Agent({
      keepAlive: true,
      timeout: agentTimeout,
      agentKeepAliveTimeoutBuffer: keepAliveBuffer,
    });
    const { port } = server.address();

    http.get({ port, agent }, common.mustCall((res) => {
      const socket = res.socket;
      res.resume();
      res.on('end', common.mustCall(() => {
        agent.once('free', common.mustCall(() => {
          assert.strictEqual(socket.timeout, idleTimeout);
          socket.once('timeout', common.mustCall(() => {
            assert.strictEqual(socket.timeout, idleTimeout);
            socket.once('close', common.mustCall(() => {
              agent.destroy();
              server.close(next);
            }));
          }));
        }));
      }));
    }));
  }));
}

// 6. https.Agent restores agent.options.timeout on pooled reuse too.
function testHttpsAgentKeepAliveReuse(next) {
  if (!common.hasCrypto) {
    next();
    return;
  }

  const https = require('node:https');
  const fixtures = require('../common/fixtures');
  let reqCount = 0;
  let responseTimer;

  const server = https.createServer({
    key: fixtures.readKey('agent1-key.pem'),
    cert: fixtures.readKey('agent1-cert.pem'),
  }, common.mustCall((req, res) => {
    res.setHeader('Keep-Alive', `timeout=${serverHintSeconds}`);
    reqCount++;
    if (reqCount === 1) {
      res.end('first');
      return;
    }
    responseTimer = setTimeout(() => {
      res.end('second');
    }, idleTimeout * 2);
  }, 2));
  server.keepAliveTimeout = serverHintSeconds * 1000 + 10_000;

  server.listen(0, common.mustCall(() => {
    const agent = new https.Agent({
      keepAlive: true,
      timeout: agentTimeout,
      agentKeepAliveTimeoutBuffer: keepAliveBuffer,
      rejectUnauthorized: false,
    });
    const { port } = server.address();

    https.get({ port, agent }, common.mustCall((res1) => {
      const socket = res1.socket;
      assert.strictEqual(socket.timeout, agentTimeout);
      res1.resume();
      res1.on('end', common.mustCall(() => {
        agent.once('free', common.mustCall(() => {
          setImmediate(common.mustCall(() => {
            assert.strictEqual(socket.timeout, idleTimeout);

            const req2 = https.get({ port, agent }, common.mustCall((res2) => {
              let body = '';
              res2.setEncoding('utf8');
              res2.on('data', (chunk) => { body += chunk; });
              res2.on('end', common.mustCall(() => {
                assert.strictEqual(body, 'second');
                clearTimeout(responseTimer);
                agent.destroy();
                server.close(next);
              }));
            }));

            req2.on('socket', common.mustCall((reusedSocket) => {
              assert.strictEqual(reusedSocket, socket);
              assert.strictEqual(req2.reusedSocket, true);
              assert.strictEqual(reusedSocket.timeout, agentTimeout);
            }));
            req2.on('timeout', common.mustNotCall('reused https request must not time out on keep-alive hint'));
          }));
        }));
      }));
    }));
  }));
}

// 7. Agent without a configured timeout keeps socket.timeout at 0 on reuse
//    even when the server sends a Keep-Alive hint.
function testNoAgentTimeoutStaysZeroOnReuse(next) {
  const server = createKeepAliveServer(common.mustCall((req, res) => {
    res.end('ok');
  }, 2));

  server.listen(0, common.mustCall(() => {
    const agent = new http.Agent({
      keepAlive: true,
      agentKeepAliveTimeoutBuffer: keepAliveBuffer,
    });
    const { port } = server.address();

    http.get({ port, agent }, common.mustCall((res1) => {
      const socket = res1.socket;
      res1.resume();
      res1.on('end', common.mustCall(() => {
        agent.once('free', common.mustCall(() => {
          setImmediate(common.mustCall(() => {
            assert.strictEqual(socket.timeout, 0);

            const req2 = http.get({ port, agent }, common.mustCall((res2) => {
              res2.resume();
              res2.on('end', common.mustCall(() => {
                agent.destroy();
                server.close(next);
              }));
            }));

            req2.on('socket', common.mustCall((reusedSocket) => {
              assert.strictEqual(reusedSocket, socket);
              assert.strictEqual(req2.reusedSocket, true);
              assert.strictEqual(reusedSocket.timeout, 0);
            }));
          }));
        }));
      }));
    }));
  }));
}

// 8. Custom Agent returning a plain Duplex without setTimeout() still works
//    when req.timeout === agent.options.timeout (including timeout: 0 with no
//    agent timeout).
function testDuplexWithoutSetTimeout(agentOptions, reqTimeout, next) {
  const { Duplex } = require('node:stream');

  class DuplexAgent extends http.Agent {
    createConnection() {
      let sent = false;
      const s = new Duplex({
        read() {
          if (sent) {
            this.push(null);
            return;
          }
          sent = true;
          this.push('HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok');
        },
        write(chunk, enc, cb) {
          cb();
        },
      });
      return s;
    }
  }

  const agent = new DuplexAgent(agentOptions);
  const req = http.get({
    host: 'localhost',
    port: 80,
    agent,
    timeout: reqTimeout,
  }, common.mustCall((res) => {
    let body = '';
    res.setEncoding('utf8');
    res.on('data', (chunk) => { body += chunk; });
    res.on('end', common.mustCall(() => {
      assert.strictEqual(body, 'ok');
      next();
    }));
  }));
  req.on('error', common.mustNotCall());
}

const cases = [
  testKeepAliveHintDoesNotBleedIntoReusedRequest,
  (next) => testPerRequestTimeoutOptionOnReuse(agentTimeout, agentTimeout, next),
  (next) => testPerRequestTimeoutOptionOnReuse(agentTimeout + 500, agentTimeout + 500, next),
  (next) => testPerRequestTimeoutOptionOnReuse(0, 0, next),
  testReqSetTimeoutAndClearTimeoutOnReuse,
  testCustomReuseSocketTimeoutPreserved,
  testIdleSocketStillExpiresOnKeepAliveHint,
  testHttpsAgentKeepAliveReuse,
  testNoAgentTimeoutStaysZeroOnReuse,
  (next) => testDuplexWithoutSetTimeout({}, 0, next),
  (next) => testDuplexWithoutSetTimeout({ timeout: 1000 }, 1000, next),
];

function run(i) {
  if (i < cases.length) {
    cases[i](common.mustCall(() => run(i + 1)));
  }
}

run(0);
