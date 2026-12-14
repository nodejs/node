'use strict';
const common = require('../common');
const assert = require('assert');
const http = require('http');
const net = require('net');

// The order in which batched servers read requests and write responses:
// early responses, pipelining, backpressure and connections that end while
// something is pending.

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

// A raw connection. `received` is what the server sent so far, `until()`
// resolves once that matches a pattern, and `done` when the connection
// closes.
function connect(port) {
  const socket = net.connect(port, '127.0.0.1');
  const waiting = [];
  socket.received = '';
  socket.setEncoding('latin1');
  socket.on('data', (chunk) => {
    socket.received += chunk;
    for (const check of waiting.splice(0)) check();
  });
  socket.on('error', () => {});
  socket.done = new Promise((resolve) => {
    socket.on('close', () => resolve(socket.received));
  });
  socket.until = (pattern) => new Promise((resolve) => {
    const check = () => {
      if (pattern.test(socket.received)) {
        resolve();
      } else {
        waiting.push(check);
      }
    };
    check();
  });
  return socket;
}

// Resolves once the server has read what was written to it before: reads
// are served in order, and this one is answered.
function settled(port) {
  const socket = connect(port);
  socket.write('GET /settled HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n');
  return socket.done;
}

function bodies(text) {
  return text.split('HTTP/1.1 ').slice(1)
    .map((response) => response.slice(response.indexOf('\r\n\r\n') + 4));
}

function withResolvers() {
  let resolve;
  const promise = new Promise((res) => { resolve = res; });
  return { promise, resolve };
}

const kLarge = 16 * 1024 * 1024;

const tests = [];
function test(name, fn) {
  tests.push({ name, fn });
}

test('the body of a request arrives after an early response', async () => {
  const ended = withResolvers();
  const { server, port } = await start(common.mustCall((req, res) => {
    let body = '';
    req.setEncoding('latin1');
    req.on('data', (chunk) => { body += chunk; });
    req.on('end', common.mustCall(() => ended.resolve(body)));
    res.end('early');
  }));
  const socket = connect(port);
  socket.write('POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\nhello');
  await socket.until(/early$/);
  socket.write('world');
  assert.strictEqual(await ended.promise, 'helloworld');
  socket.destroy();
  await stop(server);
});

test('a request cut short after an early response is aborted', async () => {
  const aborted = withResolvers();
  const { server, port } = await start(common.mustCall((req, res) => {
    req.resume();
    req.on('end', common.mustNotCall());
    req.on('error', common.mustCall((err) => {
      assert.strictEqual(err.code, 'ECONNRESET');
      aborted.resolve();
    }));
    res.end('early');
  }));
  const socket = connect(port);
  socket.write('POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\nhello');
  await socket.until(/early$/);
  socket.destroy();
  await aborted.promise;
  await stop(server);
});

test('an early response that closes waits for the rest of the request', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    req.resume();
    res.setHeader('Connection', 'close');
    res.end('early');
  }));
  const socket = connect(port);
  socket.write('POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\nhello');
  await socket.until(/early$/);
  // A second request is not served.
  socket.write('worldGET / HTTP/1.1\r\nHost: x\r\n\r\n');
  assert.deepStrictEqual(bodies(await socket.done), ['early']);
  await stop(server);
});

test('bytes after the last request of a connection are ignored', async () => {
  const delivered = withResolvers();
  const { server, port } = await start(common.mustCall((req, res) => {
    if (req.url === '/settled') return res.end();
    delivered.resolve(res);
  }, 2));
  const socket = connect(port);
  socket.write('GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n');
  const res = await delivered.promise;
  socket.write('GET /ignored HTTP/1.1\r\nHost: x\r\n\r\n');
  await settled(port);
  res.end('ok');
  assert.deepStrictEqual(bodies(await socket.done), ['ok']);
  await stop(server);
});

test('as many pipelined requests as are parsed ahead', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end(req.url);
  }, 33));
  const socket = connect(port);
  let requests = '';
  for (let i = 0; i < 32; i++) requests += `GET /${i} HTTP/1.1\r\nHost: x\r\n\r\n`;
  socket.write(requests);
  await socket.until(/\/31$/);
  socket.write('GET /last HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n');
  const received = bodies(await socket.done);
  assert.strictEqual(received.length, 33);
  assert.strictEqual(received[32], '/last');
  await stop(server);
});

test('a pipelined response can come long after the one before it', async () => {
  const second = withResolvers();
  const { server, port } = await start(common.mustCall((req, res) => {
    if (req.url === '/1') return res.end('one');
    second.resolve(res);
  }, 2));
  const socket = connect(port);
  socket.write('GET /1 HTTP/1.1\r\nHost: x\r\n\r\n' +
               'GET /2 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n');
  await socket.until(/one$/);
  (await second.promise).end('two');
  assert.deepStrictEqual(bodies(await socket.done), ['one', 'two']);
  await stop(server);
});

test('reading stops while pipelined requests pile up', async () => {
  const pending = [];
  const parsedAhead = withResolvers();
  let hold = true;
  let served = 0;
  const { server, port } = await start(common.mustCallAtLeast((req, res) => {
    if (req.url === '/settled') return res.end();
    served++;
    if (!hold) return res.end(req.url);
    pending.push({ req, res });
    if (pending.length === 32) parsedAhead.resolve();
  }));
  const socket = connect(port);
  const request = (path, last) =>
    `GET /${path} HTTP/1.1\r\nHost: x\r\n${last ? 'Connection: close\r\n' : ''}\r\n`;
  let requests = '';
  for (let i = 0; i < 32; i++) requests += request(i);
  socket.write(requests);
  await parsedAhead.promise;

  // More than the server keeps of requests it cannot parse yet.
  const kMore = 4000;
  requests = '';
  for (let i = 0; i < kMore; i++) requests += request(`more${i}`, i === kMore - 1);
  assert.ok(requests.length > 2 * 64 * 1024);
  socket.write(requests);
  for (let i = 0; i < 4; i++) await settled(port);
  assert.strictEqual(served, 32);

  // Neither an answer out of order nor resume() make the server read on.
  hold = false;
  pending[1].res.end(pending[1].req.url);
  const serverSocket = pending[0].req.socket;
  serverSocket.pause();
  serverSocket.resume();
  await settled(port);
  assert.strictEqual(served, 32);
  assert.strictEqual(socket.received, '');

  for (const { req, res } of pending) {
    if (!res.writableEnded) res.end(req.url);
  }
  const received = bodies(await socket.done);
  assert.strictEqual(received.length, 32 + kMore);
  assert.strictEqual(received[1], '/1');
  assert.strictEqual(received[32], '/more0');
  assert.strictEqual(received.at(-1), `/more${kMore - 1}`);
  await stop(server);
});

test('a paused socket reads no further requests', async () => {
  let serverSocket;
  let served = 0;
  const { server, port } = await start(common.mustCall((req, res) => {
    if (req.url === '/settled') return res.end();
    served++;
    serverSocket = req.socket;
    if (req.url === '/1') serverSocket.pause();
    res.end(req.url);
  }, 3));
  const socket = connect(port);
  socket.write('GET /1 HTTP/1.1\r\nHost: x\r\n\r\n');
  await socket.until(/\/1$/);
  socket.write('GET /2 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n');
  await settled(port);
  assert.strictEqual(served, 1);
  serverSocket.resume();
  assert.deepStrictEqual(bodies(await socket.done), ['/1', '/2']);
  await stop(server);
});

test('a response after socket.end() is dropped', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    req.socket.end();
    setImmediate(common.mustCall(() => res.end('late')));
  }));
  const socket = connect(port);
  socket.write('GET / HTTP/1.1\r\nHost: x\r\n\r\n');
  assert.strictEqual(await socket.done, '');
  await stop(server);
});

test('destroying a socket cancels what is still to write', async () => {
  const closed = withResolvers();
  const { server, port } = await start(common.mustCall((req, res) => {
    req.socket.on('close', closed.resolve);
    res.write(Buffer.alloc(kLarge));
    setImmediate(common.mustCall(() => req.socket.destroy()));
  }));
  const socket = net.connect(port, '127.0.0.1');
  socket.pause();
  socket.on('error', () => {});
  socket.write('GET / HTTP/1.1\r\nHost: x\r\n\r\n');
  await closed.promise;
  socket.destroy();
  await stop(server);
});

test('close() leaves a request that is arriving alone', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    if (req.url === '/settled') return res.end();
    res.end('ok');
  }, 2));
  const socket = connect(port);
  socket.write('GET / HTTP/1.1\r\nHost: x\r\n');
  await settled(port);
  server.closeIdleConnections();
  const closed = new Promise((resolve) => server.close(resolve));
  socket.write('Connection: close\r\n\r\n');
  assert.deepStrictEqual(bodies(await socket.done), ['ok']);
  await closed;
});

test('clientError listeners can pause and resume the socket', async () => {
  const { server, port } = await start(common.mustNotCall());
  server.on('clientError', common.mustCall((err, socket) => {
    assert.strictEqual(err.code, 'HPE_INVALID_METHOD');
    socket.pause();
    socket.resume();
    socket.end('HTTP/1.1 400 Bad Request\r\n\r\n');
  }));
  const socket = connect(port);
  socket.write('not a request\r\n\r\n');
  assert.strictEqual(await socket.done, 'HTTP/1.1 400 Bad Request\r\n\r\n');
  await stop(server);
});

test('listen() reports an address that cannot be bound', async () => {
  const server = http.createServer({ batched: true }, common.mustNotCall());
  // An address reserved for documentation, that no interface has.
  server.listen(0, '192.0.2.1', common.mustNotCall());
  const [err] = await new Promise((resolve) => {
    server.on('error', (...args) => resolve(args));
  });
  assert.strictEqual(err.code, 'EADDRNOTAVAIL');
  assert.strictEqual(err.syscall, 'listen');
  assert.strictEqual(server.listening, false);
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
