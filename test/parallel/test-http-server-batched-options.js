// Flags: --verify-base-objects
'use strict';
const common = require('../common');
const assert = require('assert');
const dc = require('diagnostics_channel');
const http = require('http');
const net = require('net');

// Options, properties, events and default error replies of batched servers.

common.expectWarning('ExperimentalWarning',
                     'http.createServer() batched option is an experimental ' +
                     'feature and might change at any time');

async function start(handler, options) {
  const server = http.createServer({ batched: true, ...options }, handler);
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  return { server, port: server.address().port };
}

function stop(server) {
  return new Promise((resolve) => {
    server.closeAllConnections();
    server.close(resolve);
  });
}

// Writes `data` to a raw connection, or calls it with the socket, and
// resolves with everything received until the connection closes.
function raw(port, data) {
  return new Promise((resolve) => {
    const socket = net.connect(port, '127.0.0.1');
    let received = '';
    socket.setEncoding('latin1');
    socket.on('data', (chunk) => { received += chunk; });
    socket.on('error', () => {});
    socket.on('close', () => resolve(received));
    if (typeof data === 'function') {
      data(socket);
    } else {
      socket.write(data);
    }
  });
}

const get = 'GET / HTTP/1.1\r\nHost: x\r\n\r\n';
const getAndClose = 'GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n';

const tests = [];
function test(name, fn) {
  tests.push({ name, fn });
}

test('server properties are read and written like on http.Server', async () => {
  const server = http.createServer({ batched: true }, common.mustNotCall());
  assert.strictEqual(server.listening, false);
  assert.strictEqual(server._handle, null);
  server._handle = {};
  assert.strictEqual(server._handle, null);
  assert.strictEqual(server.address(), null);

  assert.strictEqual(server.maxHeaderSize, undefined);
  server.maxHeaderSize = 4096;
  assert.strictEqual(server.maxHeaderSize, 4096);
  assert.strictEqual(server.maxHeadersCount, null);
  server.maxHeadersCount = 100;
  assert.strictEqual(server.maxHeadersCount, 100);
  assert.strictEqual(server.maxConnections, undefined);
  server.maxConnections = 10;
  assert.strictEqual(server.maxConnections, 10);
  assert.strictEqual(server.keepAliveTimeoutBuffer, 1000);
  server.keepAliveTimeoutBuffer = 500;
  assert.strictEqual(server.keepAliveTimeoutBuffer, 500);

  // Without a handle the calls only record the state.
  assert.strictEqual(server.unref(), server);
  assert.strictEqual(server.ref(), server);
  server.closeIdleConnections();
  server.closeAllConnections();
  const count = await new Promise((resolve) => {
    assert.strictEqual(server.getConnections(common.mustSucceed(resolve)),
                       server);
  });
  assert.strictEqual(count, 0);

  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  assert.strictEqual(server.unref(), server);
  assert.strictEqual(server.ref(), server);
  // The limits apply to the listening server too.
  server.maxHeadersCount = 50;
  server.maxConnections = 5;
  server.keepAliveTimeoutBuffer = 1000;
  await stop(server);
});

test('getConnections() counts the open connections', async () => {
  const { server, port } = await start(common.mustNotCall());
  const client = net.connect(port, '127.0.0.1');
  await new Promise((resolve) => server.once('connection', resolve));
  const count = await new Promise((resolve) => {
    server.getConnections(common.mustSucceed(resolve));
  });
  assert.strictEqual(count, 1);
  // The callback is optional.
  assert.strictEqual(server.getConnections(), server);
  client.destroy();
  await stop(server);
});

test('connections dropped on a Unix socket have no addresses', async () => {
  if (common.isWindows) return;
  const tmpdir = require('../common/tmpdir');
  tmpdir.refresh();
  const server = http.createServer({ batched: true }, common.mustNotCall());
  server.maxConnections = 1;
  await new Promise((resolve) => server.listen(common.PIPE, resolve));
  const { promise, resolve } = Promise.withResolvers();
  server.on('drop', common.mustCall((data) => {
    assert.strictEqual(data, undefined);
    resolve();
  }));
  const first = net.connect(common.PIPE);
  await new Promise((resolve) => first.on('connect', resolve));
  const second = net.connect(common.PIPE);
  second.on('error', () => {});
  await promise;
  first.destroy();
  second.destroy();
  await stop(server);
});

test('close() on a server that is not listening', async () => {
  const server = http.createServer({ batched: true }, common.mustNotCall());
  const err = await new Promise((resolve) => server.close(resolve));
  assert.strictEqual(err.code, 'ERR_SERVER_NOT_RUNNING');
  // Without a callback 'close' is still emitted.
  await new Promise((resolve) => server.once('close', resolve).close());

  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const { promise, resolve } = Promise.withResolvers();
  server.close(common.mustSucceed());
  server.close(common.mustCall((err) => {
    assert.strictEqual(err.code, 'ERR_SERVER_NOT_RUNNING');
    resolve();
  }));
  await promise;
});

test('servers are async disposable', async () => {
  const server = http.createServer({ batched: true }, common.mustNotCall());
  // Nothing to close yet.
  await server[Symbol.asyncDispose]();
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  server.on('close', common.mustCall());
  await server[Symbol.asyncDispose]();
  assert.strictEqual(server.listening, false);
});

test('an unref()ed server does not keep the process alive', async () => {
  const server = http.createServer({ batched: true }, common.mustNotCall());
  server.unref();
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  assert.strictEqual(server.listening, true);
});

test('closeIdleConnections() closes connections whose response ended', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end('ok');
    server.closeIdleConnections();
  }));
  const text = await raw(port, get);
  assert.match(text, /^HTTP\/1\.1 200 OK\r\n/);
  assert.match(text, /\r\n\r\nok$/);
  await stop(server);
});

test('maxHeadersCount limits the headers of a request', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end(JSON.stringify(req.rawHeaders));
  }));
  server.maxHeadersCount = 2;
  const accepted = await raw(port, getAndClose);
  assert.deepStrictEqual(
    JSON.parse(accepted.slice(accepted.indexOf('\r\n\r\n') + 4)),
    ['Host', 'x', 'Connection', 'close']);
  const refused = await raw(port,
                            'GET / HTTP/1.1\r\nHost: x\r\nX-A: 1\r\n' +
                            'Connection: close\r\n\r\n');
  assert.match(refused, /^HTTP\/1\.1 431 Request Header Fields Too Large\r\n/);
  await stop(server);
});

test('requests without a Host header are refused', async () => {
  const { server, port } = await start(common.mustNotCall());
  const text = await raw(port, 'GET / HTTP/1.1\r\n\r\n');
  assert.match(text, /^HTTP\/1\.1 400 Bad Request\r\n/);
  assert.match(text, /\r\nConnection: close\r\n/);
  await stop(server);

  const lenient = await start(common.mustCall((req, res) => res.end('ok')), {
    requireHostHeader: false,
  });
  const accepted = await raw(lenient.port,
                             'GET / HTTP/1.1\r\nConnection: close\r\n\r\n');
  assert.match(accepted, /^HTTP\/1\.1 200 OK\r\n/);
  await stop(lenient.server);
});

test('optimizeEmptyRequests skips the body of requests without one', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    if (req.method === 'GET') {
      assert.strictEqual(req.readableEnded, req.url === '/');
      res.end('empty');
      return;
    }
    let body = '';
    req.setEncoding('latin1');
    req.on('data', (chunk) => { body += chunk; });
    req.on('end', common.mustCall(() => res.end(body)));
  }, 3), { optimizeEmptyRequests: true });
  const base = `http://127.0.0.1:${port}`;
  assert.strictEqual(await (await fetch(base)).text(), 'empty');
  // A request that announces a body, even an empty one, keeps its stream.
  const text = await raw(port,
                         'GET /length HTTP/1.1\r\nHost: x\r\n' +
                         'Content-Length: 0\r\nConnection: close\r\n\r\n');
  assert.match(text, /\r\n\r\nempty$/);
  const response = await fetch(base, { method: 'POST', body: 'payload' });
  assert.strictEqual(await response.text(), 'payload');
  await stop(server);
});

test('Expect headers without listeners get the default answers', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    let body = '';
    req.setEncoding('latin1');
    req.on('data', (chunk) => { body += chunk; });
    req.on('end', common.mustCall(() => res.end(body.toUpperCase())));
  }));
  const continued = await raw(port,
                              'POST / HTTP/1.1\r\nHost: x\r\n' +
                              'Expect: 100-continue\r\nContent-Length: 5\r\n' +
                              'Connection: close\r\n\r\nhello');
  assert.match(continued, /^HTTP\/1\.1 100 Continue\r\n\r\nHTTP\/1\.1 200 OK\r\n/);
  assert.match(continued, /\r\n\r\nHELLO$/);

  const failed = await raw(port,
                           'GET / HTTP/1.1\r\nHost: x\r\nExpect: other\r\n' +
                           'Connection: close\r\n\r\n');
  assert.match(failed, /^HTTP\/1\.1 417 Expectation Failed\r\n/);

  server.on('checkExpectation', common.mustCall((req, res) => {
    assert.strictEqual(req.headers.expect, 'other');
    res.end('checked');
  }));
  const checked = await raw(port,
                            'GET / HTTP/1.1\r\nHost: x\r\nExpect: other\r\n' +
                            'Connection: close\r\n\r\n');
  assert.match(checked, /^HTTP\/1\.1 200 OK\r\n/);
  assert.match(checked, /\r\n\r\nchecked$/);
  await stop(server);
});

test('CONNECT without a listener closes the connection', async () => {
  const { server, port } = await start(common.mustNotCall());
  const text = await raw(port,
                         'CONNECT example.com:443 HTTP/1.1\r\n' +
                         'Host: example.com\r\n\r\n');
  assert.strictEqual(text, '');
  await stop(server);
});

test('many pipelined heads arrive intact', async () => {
  const value = 'v'.repeat(8000);
  const count = 30;
  const { server, port } = await start(common.mustCall((req, res) => {
    assert.strictEqual(req.headers['x-value'], value);
    res.end(req.url);
  }, count));
  let request = '';
  for (let i = 0; i < count; i++) {
    request += `GET /${i} HTTP/1.1\r\nHost: x\r\nX-Value: ${value}\r\n` +
               `${i === count - 1 ? 'Connection: close\r\n' : ''}\r\n`;
  }
  const text = await raw(port, request);
  const bodies = text.split('HTTP/1.1 ').slice(1)
    .map((response) => response.slice(response.indexOf('\r\n\r\n') + 4));
  assert.deepStrictEqual(bodies,
                         Array.from({ length: count }, (_, i) => `/${i}`));
  await stop(server);
});

test('maxHeaderSize can exceed the length of a string', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end(req.headers['x-value']);
  }), { maxHeaderSize: 2 ** 31 });
  const text = await raw(port, 'GET / HTTP/1.1\r\nHost: x\r\nX-Value: ok\r\n' +
                               'Connection: close\r\n\r\n');
  assert.match(text, /\r\n\r\nok$/);
  await stop(server);
});

test('malformed requests get the default replies', async () => {
  const { server, port } = await start(common.mustCallAtLeast((req) => {
    req.resume();
  }, 0), { maxHeaderSize: 1024 });
  assert.match(await raw(port, 'FOO / HTTP/1.1\r\n\r\n'),
               /^HTTP\/1\.1 400 Bad Request\r\nConnection: close\r\n\r\n$/);
  assert.match(
    await raw(port, `GET / HTTP/1.1\r\nX-Big: ${'a'.repeat(2000)}\r\n\r\n`),
    /^HTTP\/1\.1 431 Request Header Fields Too Large\r\n/);
  assert.match(
    await raw(port,
              'POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n' +
              `\r\n1;${'a'.repeat(20000)}`),
    /^HTTP\/1\.1 413 Payload Too Large\r\n/);
  await stop(server);
});

test('requests that take too long get a 408 reply', async () => {
  const { server, port } = await start(common.mustNotCall(), {
    headersTimeout: 50,
    requestTimeout: 50,
    connectionsCheckingInterval: 10,
  });
  const text = await raw(port, 'GET / HTTP/1.1\r\nHost: x\r\n');
  assert.match(text, /^HTTP\/1\.1 408 Request Timeout\r\n/);
  await stop(server);
});

test('errors thrown by listeners are uncaught exceptions', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    if (req.url === '/request') throw new Error('request');
    if (req.url === '/data') {
      // The second chunk is emitted while the batch is dispatched.
      req.on('data', common.mustCall((chunk) => {
        if (chunk.toString() === 'b') throw new Error('data');
        client.write('b');
      }, 2));
      req.on('end', common.mustCall(() => res.end('ended')));
      return;
    }
    res.end('ok');
  }, 3));
  // The errors do not stop the server from serving what follows.
  const next = common.mustCall((message) => {
    const { promise, resolve } = Promise.withResolvers();
    process.once('uncaughtException', common.mustCall((err) => {
      assert.strictEqual(err.message, message);
      resolve();
    }));
    return promise;
  }, 3);

  let thrown = next('request');
  const failed = raw(port, 'GET /request HTTP/1.1\r\nHost: x\r\n\r\n');
  await thrown;
  server.closeAllConnections();
  assert.strictEqual(await failed, '');

  thrown = next('data');
  let client;
  const answered = raw(port, (socket) => {
    client = socket;
    socket.write('POST /data HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\n' +
                 'Connection: close\r\n\r\na');
  });
  await thrown;
  assert.match(await answered, /\r\n\r\nended$/);

  thrown = next('connection');
  server.once('connection', common.mustCall(() => {
    throw new Error('connection');
  }));
  const ok = await fetch(`http://127.0.0.1:${port}/`);
  await thrown;
  assert.strictEqual(await ok.text(), 'ok');
  await stop(server);
});

test('diagnostics channels report requests and responses', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end('ok');
  }));
  let request;
  const onStart = common.mustCall((message) => {
    request = message.request;
    assert.strictEqual(message.server, server);
    assert.strictEqual(message.socket, request.socket);
    assert.strictEqual(message.response.req, request);
  });
  const onFinish = common.mustCall((message) => {
    assert.strictEqual(message.request, request);
    assert.strictEqual(message.server, server);
    assert.strictEqual(message.response.finished, true);
  });
  dc.subscribe('http.server.request.start', onStart);
  dc.subscribe('http.server.response.finish', onFinish);
  const response = await fetch(`http://127.0.0.1:${port}/`);
  assert.strictEqual(await response.text(), 'ok');
  dc.unsubscribe('http.server.request.start', onStart);
  dc.unsubscribe('http.server.response.finish', onFinish);
  await stop(server);
});

test('streams emitted as connections are served by node:http', async () => {
  const server = http.createServer({ batched: true },
                                   common.mustCall((req, res) => {
                                     assert.ok(req.socket instanceof net.Socket);
                                     res.end('classic');
                                   }));
  const tcp = net.createServer((socket) => server.emit('connection', socket));
  await new Promise((resolve) => tcp.listen(0, '127.0.0.1', resolve));
  const text = await raw(tcp.address().port, getAndClose);
  assert.match(text, /^HTTP\/1\.1 200 OK\r\n/);
  assert.match(text, /\r\n\r\nclassic$/);
  await new Promise((resolve) => tcp.close(resolve));
  // Stops the connections check of node:http.
  await new Promise((resolve) => server.close(resolve));
});

test('requests can have more than 65535 headers', async () => {
  const count = 70000;
  const { server, port } = await start(common.mustCall((req, res) => {
    assert.strictEqual(req.rawHeaders.length, 2 * (count + 2));
    assert.strictEqual(req.rawHeaders.at(-2), 'Connection');
    assert.strictEqual(req.headersDistinct.a.length, count);
    res.end('ok');
  }), { maxHeaderSize: 1024 * 1024 });
  server.maxHeadersCount = 100000;
  const text = await raw(port, 'GET / HTTP/1.1\r\nHost: x\r\n' +
                               'a: b\r\n'.repeat(count) +
                               'Connection: close\r\n\r\n');
  assert.match(text, /ok$/);
  await stop(server);
});

test('limits that are not finite numbers are no limits', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end('ok');
  }), { keepAlive: true, keepAliveInitialDelay: 2 ** 60 });
  server.maxConnections = Infinity;
  assert.match(await raw(port, getAndClose), /ok$/);
  await stop(server);
});

(async () => {
  for (const { name, fn } of tests) {
    try {
      await fn();
    } catch (err) {
      err.message = `${name}: ${err.message}`;
      throw err;
    }
  }
})().then(common.mustCall());
