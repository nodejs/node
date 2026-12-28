'use strict';

const common = require('../common');
const assert = require('assert');
const http = require('http');
const net = require('net');

// RFC 9110 Section 7.6.1 & RFC 9112 Section 9.6:
// When ServerResponse.shouldKeepAlive is false (e.g., incoming request had
// Connection: close, HTTP/1.0 without keep-alive, server is closing, or a
// 204/304 response with Transfer-Encoding: chunked), Node must not emit
// Connection: keep-alive on the wire (except for 101 Switching Protocols),
// must emit Connection: close, and must close the connection after the
// response finishes.

function sendRawExpectClose(server, rawRequest) {
  return new Promise((resolve, reject) => {
    const socket = net.connect(server.address().port, () => {
      socket.write(rawRequest);
    });
    let data = '';
    socket.setEncoding('latin1');
    socket.on('data', (chunk) => {
      data += chunk;
    });
    socket.on('error', reject);
    socket.on('end', common.mustCall(() => {
      socket.end();
      const sep = data.indexOf('\r\n\r\n');
      assert.notStrictEqual(sep, -1, `Expected HTTP headers in: ${JSON.stringify(data)}`);
      resolve({
        head: data.slice(0, sep),
        body: data.slice(sep + 4),
      });
    }));
  });
}

function getConnectionLines(head) {
  return head
    .split('\r\n')
    .filter((line) => /^connection:/i.test(line));
}

function getConnectionTokens(head) {
  return getConnectionLines(head)
    .flatMap((line) => line.slice(line.indexOf(':') + 1).split(','))
    .map((t) => t.trim().toLowerCase())
    .filter(Boolean);
}

// 1-14: Cases where res.shouldKeepAlive is false and socket must close.
async function testForceCloseCases() {
  const cases = [
    {
      name: 'HTTP/1.1 Connection: close + setHeader(Connection, keep-alive)',
      request: 'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n',
      handler: common.mustCall((req, res) => {
        assert.strictEqual(res.shouldKeepAlive, false);
        res.setHeader('Connection', 'keep-alive');
        res.end('ok');
        assert.strictEqual(res.shouldKeepAlive, false);
      }),
      expectedTokens: ['close'],
      expectedLineCount: 1,
    },
    {
      name: 'HTTP/1.1 Connection: close + setHeaders(new Headers({ connection: keep-alive }))',
      request: 'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n',
      handler: common.mustCall((req, res) => {
        res.setHeaders(new Headers({ 'connection': 'keep-alive', 'x-test': '1' }));
        res.end('ok');
        assert.strictEqual(res.shouldKeepAlive, false);
      }),
      expectedTokens: ['close'],
      expectedLineCount: 1,
      extraAssert: common.mustCall((head) => {
        assert.match(head, /^x-test: 1$/mi);
      }),
    },
    {
      name: 'HTTP/1.1 Connection: close + Connection: keep-alive with Keep-Alive header',
      request: 'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n',
      handler: common.mustCall((req, res) => {
        res.writeHead(200, {
          'Connection': 'keep-alive',
          'Keep-Alive': 'timeout=5',
          'Content-Length': '2',
        });
        res.end('ok');
        assert.strictEqual(res.shouldKeepAlive, false);
      }),
      expectedTokens: ['close'],
      expectedLineCount: 1,
    },
    {
      name: 'HTTP/1.1 Connection: close + writeHead object with mixed-case Keep-Alive',
      request: 'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n',
      handler: common.mustCall((req, res) => {
        res.writeHead(200, { 'Connection': 'Keep-Alive', 'Content-Length': '2' });
        res.end('ok');
        assert.strictEqual(res.shouldKeepAlive, false);
      }),
      expectedTokens: ['close'],
      expectedLineCount: 1,
    },
    {
      name: 'HTTP/1.1 Connection: close + writeHead flat array',
      request: 'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n',
      handler: common.mustCall((req, res) => {
        res.writeHead(200, ['Connection', 'keep-alive', 'Content-Length', '2']);
        res.end('ok');
        assert.strictEqual(res.shouldKeepAlive, false);
      }),
      expectedTokens: ['close'],
      expectedLineCount: 1,
    },
    {
      name: 'HTTP/1.1 Connection: close + Connection: keep-alive, close',
      request: 'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n',
      handler: common.mustCall((req, res) => {
        res.writeHead(200, { 'Connection': 'keep-alive, close', 'Content-Length': '2' });
        res.end('ok');
        assert.strictEqual(res.shouldKeepAlive, false);
      }),
      expectedTokens: ['close'],
      expectedLineCount: 1,
    },
    {
      name: 'HTTP/1.1 Connection: close + Connection: keep-alive, x-custom, x-keep-alive',
      request: 'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n',
      handler: common.mustCall((req, res) => {
        res.writeHead(200, {
          'Connection': 'keep-alive, x-custom, x-keep-alive',
          'Content-Length': '2',
        });
        res.end('ok');
        assert.strictEqual(res.shouldKeepAlive, false);
      }),
      expectedTokens: ['x-custom', 'x-keep-alive', 'close'],
      expectedLineCount: 2,
    },
    {
      name: 'HTTP/1.1 Connection: close + multiple Connection headers in raw array',
      request: 'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n',
      handler: common.mustCall((req, res) => {
        res.writeHead(200, [
          'Connection', 'keep-alive',
          'Connection', 'x-custom',
          'Content-Length', '2',
        ]);
        res.end('ok');
        assert.strictEqual(res.shouldKeepAlive, false);
      }),
      expectedTokens: ['x-custom', 'close'],
      expectedLineCount: 2,
    },
    {
      name: 'HTTP/1.1 Connection: close + Connection: x-custom (no keep-alive, no close)',
      request: 'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n',
      handler: common.mustCall((req, res) => {
        res.writeHead(200, { 'Connection': 'x-custom', 'Content-Length': '2' });
        res.end('ok');
        assert.strictEqual(res.shouldKeepAlive, false);
      }),
      expectedTokens: ['x-custom', 'close'],
      expectedLineCount: 2,
    },
    {
      name: 'HTTP/1.1 Connection: close + empty Connection header',
      request: 'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n',
      handler: common.mustCall((req, res) => {
        res.writeHead(200, { 'Connection': '   ', 'Content-Length': '2' });
        res.end('ok');
        assert.strictEqual(res.shouldKeepAlive, false);
      }),
      expectedTokens: ['close'],
      expectedLineCount: 1,
    },
    {
      name: 'HTTP/1.1 Connection: close + comma-only Connection header',
      request: 'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n',
      handler: common.mustCall((req, res) => {
        res.writeHead(200, { 'Connection': ' , , ', 'Content-Length': '2' });
        res.end('ok');
        assert.strictEqual(res.shouldKeepAlive, false);
      }),
      expectedTokens: ['close'],
      expectedLineCount: 1,
    },
    {
      name: 'HTTP/1.1 Connection: close + Connection: x-foo, close (preserves formatting without duplicate close)',
      request: 'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n',
      handler: common.mustCall((req, res) => {
        res.writeHead(200, { 'Connection': 'x-foo, close', 'Content-Length': '2' });
        res.end('ok');
        assert.strictEqual(res.shouldKeepAlive, false);
      }),
      expectedTokens: ['x-foo', 'close'],
      expectedLineCount: 1,
    },
    {
      name: 'HTTP/1.1 Connection: close + non-string Connection header value',
      request: 'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n',
      handler: common.mustCall((req, res) => {
        res.writeHead(200, { 'Connection': 123, 'Content-Length': '2' });
        res.end('ok');
        assert.strictEqual(res.shouldKeepAlive, false);
      }),
      expectedTokens: ['123', 'close'],
      expectedLineCount: 2,
    },
    {
      name: 'HTTP/1.0 without keep-alive + Connection: keep-alive response',
      request: 'GET / HTTP/1.0\r\nHost: localhost\r\n\r\n',
      handler: common.mustCall((req, res) => {
        assert.strictEqual(res.shouldKeepAlive, false);
        res.writeHead(200, { 'Connection': 'keep-alive', 'Content-Length': '2' });
        res.end('ok');
        assert.strictEqual(res.shouldKeepAlive, false);
      }),
      expectedTokens: ['close'],
      expectedLineCount: 1,
    },
    {
      name: 'HTTP/1.1 Connection: close + sendingHeaders adds Connection: keep-alive',
      request: 'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n',
      handler: common.mustCall((req, res) => {
        res.on('sendingHeaders', common.mustCall(() => {
          res.setHeader('Connection', 'keep-alive');
        }));
        res.end('ok');
        assert.strictEqual(res.shouldKeepAlive, false);
      }),
      expectedTokens: ['close'],
      expectedLineCount: 1,
    },
    {
      name: 'HTTP/1.1 Connection: close + removeHeader(connection) omits Connection and still closes',
      request: 'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n',
      handler: common.mustCall((req, res) => {
        res.removeHeader('connection');
        res.end('ok');
        assert.strictEqual(res.shouldKeepAlive, false);
      }),
      expectedTokens: [],
      expectedLineCount: 0,
    },
  ];

  for (const tc of cases) {
    const server = http.createServer(tc.handler);
    await new Promise((resolve) => server.listen(0, resolve));
    try {
      const { head, body } = await sendRawExpectClose(server, tc.request);
      assert.strictEqual(body, 'ok', tc.name);
      const tokens = getConnectionTokens(head);
      assert.deepStrictEqual(tokens, tc.expectedTokens, `${tc.name}: ${head}`);
      assert.strictEqual(tokens.includes('keep-alive'), false, `${tc.name}: ${head}`);
      if (tc.expectedLineCount !== undefined) {
        assert.strictEqual(
          getConnectionLines(head).length,
          tc.expectedLineCount,
          `${tc.name}: ${head}`,
        );
      }
      if (tc.extraAssert) tc.extraAssert(head);
    } finally {
      await new Promise((resolve) => server.close(resolve));
    }
  }
}

// 204 / 304 + Transfer-Encoding: chunked + Connection: keep-alive on a
// persistent HTTP/1.1 request must still force Connection: close and close
// the socket.
async function testChunkedNoBodyStatusForcesClose() {
  for (const statusCode of [204, 304]) {
    let getterCalls = 0;
    let storeHeaderCalls = 0;
    const server = http.createServer(common.mustCall((req, res) => {
      assert.strictEqual(res.shouldKeepAlive, true);
      const origStoreHeader = res._storeHeader;
      res._storeHeader = function(...args) {
        storeHeaderCalls++;
        return origStoreHeader.apply(this, args);
      };
      const headers = {
        'Connection': 'keep-alive',
        'Transfer-Encoding': 'chunked',
        get 'X-Count'() {
          return String(++getterCalls);
        },
      };
      res.writeHead(statusCode, headers);
      res.end();
      assert.strictEqual(res.shouldKeepAlive, false);
      assert.strictEqual(res._last, true);
    }));
    await new Promise((resolve) => server.listen(0, resolve));
    try {
      const { head, body } = await sendRawExpectClose(
        server,
        'GET / HTTP/1.1\r\nHost: localhost\r\n\r\n',
      );
      assert.strictEqual(body, '');
      assert.strictEqual(getterCalls, 1, `status ${statusCode}: header getter called ${getterCalls} times`);
      assert.strictEqual(storeHeaderCalls, 1, `status ${statusCode}: _storeHeader called ${storeHeaderCalls} times`);
      assert.match(head, /^X-Count: 1$/m, `status ${statusCode}: ${head}`);
      assert.deepStrictEqual(getConnectionTokens(head), ['close'], `status ${statusCode}: ${head}`);
      assert.strictEqual(getConnectionLines(head).length, 1, `status ${statusCode}: ${head}`);
    } finally {
      await new Promise((resolve) => server.close(resolve));
    }
  }

  // Also verify partial token preservation and existing close token when
  // 204 + chunked rewrites Connection.
  {
    const server = http.createServer(common.mustCall((req, res) => {
      res.writeHead(204, [
        'Connection', 'keep-alive, x-custom',
        'X-Mid', 'ok',
        'Transfer-Encoding', 'chunked',
      ]);
      res.end();
      assert.strictEqual(res.shouldKeepAlive, false);
      assert.strictEqual(res._last, true);
    }));
    await new Promise((resolve) => server.listen(0, resolve));
    try {
      const { head, body } = await sendRawExpectClose(
        server,
        'GET / HTTP/1.1\r\nHost: localhost\r\n\r\n',
      );
      assert.strictEqual(body, '');
      assert.match(head, /^X-Mid: ok$/m);
      assert.deepStrictEqual(getConnectionTokens(head), ['x-custom', 'close']);
    } finally {
      await new Promise((resolve) => server.close(resolve));
    }
  }

  {
    const server = http.createServer(common.mustCall((req, res) => {
      res.writeHead(204, {
        'Connection': 'keep-alive, close',
        'Transfer-Encoding': 'chunked',
      });
      res.end();
      assert.strictEqual(res.shouldKeepAlive, false);
      assert.strictEqual(res._last, true);
    }));
    await new Promise((resolve) => server.listen(0, resolve));
    try {
      const { head, body } = await sendRawExpectClose(
        server,
        'GET / HTTP/1.1\r\nHost: localhost\r\n\r\n',
      );
      assert.strictEqual(body, '');
      assert.deepStrictEqual(getConnectionTokens(head), ['close']);
      assert.strictEqual(getConnectionLines(head).length, 1);
    } finally {
      await new Promise((resolve) => server.close(resolve));
    }
  }

  // 204 + chunked when forceClose is already true (incoming Connection: close)
  // and when no user Connection header is provided.
  for (const reqHeader of ['Connection: close\r\n', '']) {
    const server = http.createServer(common.mustCall((req, res) => {
      res.writeHead(204, { 'Transfer-Encoding': 'chunked' });
      res.end();
      assert.strictEqual(res.shouldKeepAlive, false);
      assert.strictEqual(res._last, true);
    }));
    await new Promise((resolve) => server.listen(0, resolve));
    try {
      const { head, body } = await sendRawExpectClose(
        server,
        `GET / HTTP/1.1\r\nHost: localhost\r\n${reqHeader}\r\n`,
      );
      assert.strictEqual(body, '');
      assert.deepStrictEqual(getConnectionTokens(head), ['close']);
      assert.strictEqual(getConnectionLines(head).length, 1);
    } finally {
      await new Promise((resolve) => server.close(resolve));
    }
  }
}

// Expect: 100-continue without writeContinue() + Connection: keep-alive.
async function testExpectContinueWithout100ForcesClose() {
  const server = http.createServer();
  server.on('checkContinue', common.mustCall((req, res) => {
    res.writeHead(417, { 'Connection': 'keep-alive', 'Content-Length': '2' });
    res.end('no');
    assert.strictEqual(res.shouldKeepAlive, false);
  }));
  await new Promise((resolve) => server.listen(0, resolve));
  try {
    const { head, body } = await sendRawExpectClose(
      server,
      'POST / HTTP/1.1\r\nHost: localhost\r\nExpect: 100-continue\r\nContent-Length: 4\r\n\r\n',
    );
    assert.strictEqual(body, 'no');
    assert.deepStrictEqual(getConnectionTokens(head), ['close']);
    assert.strictEqual(getConnectionLines(head).length, 1);
  } finally {
    await new Promise((resolve) => server.close(resolve));
  }
}

// Custom ServerResponse subclass inherits kIsServerResponse and enforces close.
async function testServerResponseSubclass() {
  class CustomResponse extends http.ServerResponse {}
  const server = http.createServer(
    { ServerResponse: CustomResponse },
    common.mustCall((req, res) => {
      assert.ok(res instanceof CustomResponse);
      res.writeHead(200, { 'Connection': 'keep-alive', 'Content-Length': '2' });
      res.end('ok');
      assert.strictEqual(res.shouldKeepAlive, false);
    }),
  );
  await new Promise((resolve) => server.listen(0, resolve));
  try {
    const { head, body } = await sendRawExpectClose(
      server,
      'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n',
    );
    assert.strictEqual(body, 'ok');
    assert.deepStrictEqual(getConnectionTokens(head), ['close']);
  } finally {
    await new Promise((resolve) => server.close(resolve));
  }
}

// Server closing during an active request + user Connection: keep-alive.
async function testServerClosingOverridesKeepAlive() {
  const server = http.createServer({ keepAliveTimeout: 0 }, common.mustCall((req, res) => {
    server.close();
    res.writeHead(200, { 'Connection': 'keep-alive', 'Content-Length': '2' });
    res.end('ok');
    assert.strictEqual(res.shouldKeepAlive, false);
  }));
  await new Promise((resolve) => server.listen(0, resolve));
  const { head, body } = await sendRawExpectClose(
    server,
    'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n',
  );
  assert.strictEqual(body, 'ok');
  assert.deepStrictEqual(getConnectionTokens(head), ['close']);
  assert.strictEqual(getConnectionLines(head).length, 1);
}

// Normal HTTP/1.1 keep-alive and HTTP/1.0 keep-alive requests still persist.
async function testNormalKeepAlivePersists() {
  for (const requestLine of [
    'GET / HTTP/1.1\r\nHost: localhost\r\n\r\n',
    'GET / HTTP/1.0\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n',
  ]) {
    let count = 0;
    const server = http.createServer(common.mustCall((req, res) => {
      count++;
      assert.strictEqual(res.shouldKeepAlive, true);
      res.writeHead(200, {
        'Connection': 'keep-alive',
        'Content-Length': '2',
      });
      res.end(`r${count}`);
    }, 2));
    await new Promise((resolve) => server.listen(0, resolve));

    try {
      const heads = await new Promise((resolve, reject) => {
        const collected = [];
        const socket = net.connect(server.address().port, () => {
          socket.write(requestLine);
        });
        let data = '';
        let responsesSeen = 0;
        let settled = false;
        socket.setEncoding('latin1');
        socket.on('error', reject);
        socket.on('end', () => {
          if (!settled) {
            reject(new Error(`Socket closed prematurely after ${responsesSeen} response(s)`));
          }
        });
        socket.on('close', () => {
          if (!settled) {
            reject(new Error(`Socket closed prematurely after ${responsesSeen} response(s)`));
          }
        });
        socket.on('data', (chunk) => {
          data += chunk;
          if (responsesSeen === 0 && data.endsWith('\r\n\r\nr1')) {
            responsesSeen = 1;
            collected.push(data.slice(0, data.indexOf('\r\n\r\n')));
            data = '';
            socket.write(requestLine);
          } else if (responsesSeen === 1 && data.endsWith('\r\n\r\nr2')) {
            responsesSeen = 2;
            settled = true;
            collected.push(data.slice(0, data.indexOf('\r\n\r\n')));
            socket.end();
            resolve(collected);
          }
        });
      });
      assert.deepStrictEqual(getConnectionTokens(heads[0]), ['keep-alive']);
      assert.deepStrictEqual(getConnectionTokens(heads[1]), ['keep-alive']);
    } finally {
      await new Promise((resolve) => server.close(resolve));
    }
  }
}

// 101 Switching Protocols is exempt from forcing Connection: close,
// including when statusCode is set to string '101' in a sendingHeaders listener.
async function test101UpgradeExempt() {
  for (const useSendingHeadersString of [false, true]) {
    const server = http.createServer(common.mustCall((req, res) => {
      res.shouldKeepAlive = false;
      if (useSendingHeadersString) {
        res.on('sendingHeaders', common.mustCall(() => {
          res.statusCode = '101';
        }));
        res.writeHead(200, {
          Connection: 'upgrade',
          Upgrade: 'testproto',
        });
      } else {
        res.writeHead(101, {
          Connection: 'upgrade',
          Upgrade: 'testproto',
        });
      }
      res.flushHeaders();
      assert.strictEqual(res._last, false);
      assert.match(res._header, /^Connection: upgrade\r\n/m);
      assert.doesNotMatch(res._header, /^Connection: close\r\n/m);
      res.socket.end();
    }));
    await new Promise((resolve) => server.listen(0, resolve));

    try {
      const { head } = await sendRawExpectClose(
        server,
        'GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n',
      );
      assert.match(head, /^HTTP\/1\.1 101 Switching Protocols\r\n/);
      assert.deepStrictEqual(getConnectionTokens(head), ['upgrade']);
    } finally {
      await new Promise((resolve) => server.close(resolve));
    }
  }
}

// Normal HTTP/1.1 response advertising upgrade + keep-alive still works
// when shouldKeepAlive is true.
async function testUpgradeAdvertisementOnKeepAlive() {
  const server = http.createServer(common.mustCall((req, res) => {
    res.writeHead(200, {
      'Connection': 'upgrade, keep-alive',
      'Upgrade': 'h2c',
      'Content-Length': '2',
    });
    res.end('ok');
  }));
  await new Promise((resolve) => server.listen(0, resolve));

  try {
    const head = await new Promise((resolve, reject) => {
      const socket = net.connect(server.address().port, () => {
        socket.write('GET / HTTP/1.1\r\nHost: localhost\r\n\r\n');
      });
      let data = '';
      let settled = false;
      socket.setEncoding('latin1');
      socket.on('error', reject);
      socket.on('end', () => {
        if (!settled) reject(new Error('Socket closed prematurely'));
      });
      socket.on('close', () => {
        if (!settled) reject(new Error('Socket closed prematurely'));
      });
      socket.on('data', (chunk) => {
        data += chunk;
        if (data.endsWith('\r\n\r\nok')) {
          settled = true;
          socket.end();
          resolve(data.slice(0, data.indexOf('\r\n\r\n')));
        }
      });
    });
    assert.deepStrictEqual(getConnectionTokens(head), ['upgrade', 'keep-alive']);
  } finally {
    await new Promise((resolve) => server.close(resolve));
  }
}

// ClientRequest isolation: user Connection: keep-alive on a ClientRequest
// with agent: false (shouldKeepAlive initially false) is not rewritten.
async function testClientRequestIsolation() {
  const server = http.createServer(common.mustCall((req, res) => {
    assert.strictEqual(req.headers.connection, 'keep-alive');
    res.writeHead(200, { 'Connection': 'close', 'Content-Length': '2' });
    res.end('ok');
  }));
  await new Promise((resolve) => server.listen(0, resolve));

  try {
    await new Promise((resolve, reject) => {
      const req = http.request({
        port: server.address().port,
        agent: false,
        headers: { Connection: 'keep-alive' },
      }, common.mustCall((res) => {
        res.resume();
        res.on('end', resolve);
      }));
      req.on('error', reject);
      req.end();
    });
  } finally {
    await new Promise((resolve) => server.close(resolve));
  }
}

(async () => {
  await testForceCloseCases();
  await testChunkedNoBodyStatusForcesClose();
  await testExpectContinueWithout100ForcesClose();
  await testServerResponseSubclass();
  await testServerClosingOverridesKeepAlive();
  await testNormalKeepAlivePersists();
  await test101UpgradeExempt();
  await testUpgradeAdvertisementOnKeepAlive();
  await testClientRequestIsolation();
})().then(common.mustCall());
