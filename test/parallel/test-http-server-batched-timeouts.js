'use strict';
const common = require('../common');
const assert = require('assert');
const http = require('http');
const net = require('net');
const tmpdir = require('../common/tmpdir');

// What the periodic check of the connections of a batched server does to
// each kind of connection. Servers start without timeouts, and get them
// once the connections are in the state under test.

common.expectWarning('ExperimentalWarning',
                     'http.createServer() batched option is an experimental ' +
                     'feature and might change at any time');

const kNoTimeouts = {
  headersTimeout: 0,
  requestTimeout: 0,
  keepAliveTimeout: 0,
  connectionsCheckingInterval: 1,
};

async function start(handler, options, address = [0, '127.0.0.1']) {
  const server = http.createServer({
    batched: true,
    ...kNoTimeouts,
    ...options,
  }, (req, res) => {
    if (req.url === '/settled') return res.end();
    handler(req, res);
  });
  await new Promise((resolve) => server.listen(...address, resolve));
  const { port } = Object(server.address());
  return { server, port, at: port === undefined ? [address[0]] : [port, '127.0.0.1'] };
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
function connect(at) {
  const socket = net.connect(...at);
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
function settled(at) {
  const socket = connect(at);
  socket.write('GET /settled HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n');
  return socket.done;
}

// Resolves once the server has checked its connections with the timeouts
// given: a connection with half a request head is what tells.
async function checked(server, at, timeouts) {
  const probe = connect(at);
  probe.write('GET /probe HTTP/1.1\r\n');
  await settled(at);
  Object.assign(server, timeouts);
  assert.match(await probe.done, /^HTTP\/1\.1 408 Request Timeout\r\n/);
  Object.assign(server, kNoTimeouts);
}

const kExpired = { requestTimeout: 1, headersTimeout: 1 };
const kTimedOut = /^HTTP\/1\.1 408 Request Timeout\r\n/;
const get = 'GET / HTTP/1.1\r\nHost: x\r\n\r\n';

function withResolvers() {
  let resolve;
  const promise = new Promise((res) => { resolve = res; });
  return { promise, resolve };
}

const tests = [];
function test(name, options, fn = options) {
  tests.push({ name, options, fn });
}

test('a request body that takes too long', async () => {
  const started = withResolvers();
  const { server, at } = await start(common.mustCall((req, res) => {
    req.resume();
    req.on('error', common.mustCall((err) => {
      assert.strictEqual(err.code, 'ECONNRESET');
    }));
    started.resolve();
  }));
  const socket = connect(at);
  socket.write('POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\nhello');
  await started.promise;
  await settled(at);
  // Only the time of the whole request has a limit.
  server.requestTimeout = 1;
  assert.match(await socket.done, kTimedOut);
  await stop(server);
});

test('a request head without a time limit of its own', async () => {
  const { server, at } = await start(common.mustNotCall());
  const socket = connect(at);
  socket.write('GET / HTTP/1.1\r\n');
  await settled(at);
  server.requestTimeout = 1;
  assert.match(await socket.done, kTimedOut);
  await stop(server);
});

test('connections that send nothing', async () => {
  const { server, at } = await start(common.mustNotCall());
  const socket = connect(at);
  await settled(at);
  Object.assign(server, kExpired);
  assert.match(await socket.done, kTimedOut);
  await stop(server);
});

test('Unix socket connections that send nothing', {
  skip: common.isWindows,
}, async () => {
  tmpdir.refresh();
  const { server, at } = await start(common.mustCall((req, res) => {
    res.end(req.url);
  }), {}, [common.PIPE]);
  const socket = connect(at);
  await checked(server, at, kExpired);
  socket.write('GET /late HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n');
  assert.match(await socket.done, /\r\n\r\n\/late$/);
  await stop(server);
});

test('connections left open after a timeout', async () => {
  const kept = withResolvers();
  let errors = 0;
  const { server, at } = await start(common.mustNotCall());
  server.on('clientError', common.mustCall((err, socket) => {
    assert.strictEqual(err.code, 'ERR_HTTP_REQUEST_TIMEOUT');
    if (++errors === 1) return kept.resolve(socket);
    socket.end('HTTP/1.1 408 Request Timeout\r\n\r\n');
  }, 2));

  // A client that sends nothing in time.
  const client = connect(at);
  await settled(at);
  Object.assign(server, kExpired);
  const socket = await kept.promise;
  Object.assign(server, kNoTimeouts);

  // Neither what the client sends next nor the next check are reported.
  client.write(get);
  await settled(at);
  await checked(server, at, {
    ...kExpired,
    keepAliveTimeout: 1,
    keepAliveTimeoutBuffer: 0,
  });
  socket.end('HTTP/1.1 408 Request Timeout\r\n\r\n');
  assert.strictEqual(await client.done, 'HTTP/1.1 408 Request Timeout\r\n\r\n');
  await stop(server);
});

test('connections left open after a parse error', async () => {
  const kept = withResolvers();
  const { server, at } = await start(common.mustNotCall());
  server.on('clientError', common.mustCall((err, socket) => {
    if (err.code === 'ERR_HTTP_REQUEST_TIMEOUT') {
      socket.end('HTTP/1.1 408 Request Timeout\r\n\r\n');
      return;
    }
    assert.strictEqual(err.code, 'HPE_INVALID_METHOD');
    kept.resolve(socket);
  }, 2));
  const client = connect(at);
  client.write('not a request\r\n\r\n');
  const socket = await kept.promise;
  await checked(server, at, {
    ...kExpired,
    keepAliveTimeout: 1,
    keepAliveTimeoutBuffer: 0,
  });
  socket.end('HTTP/1.1 400 Bad Request\r\n\r\n');
  assert.strictEqual(await client.done, 'HTTP/1.1 400 Bad Request\r\n\r\n');
  await stop(server);
});

for (const keepAliveTimeout of [0, 60_000]) {
  test(`idle connections with keepAliveTimeout ${keepAliveTimeout}`, async () => {
    const pending = withResolvers();
    const { server, at } = await start(common.mustCall((req, res) => {
      if (req.url === '/pending') return pending.resolve(res);
      res.end(req.url);
    }, 3), { keepAliveTimeout });
    const idle = connect(at);
    idle.write(get);
    await idle.until(/\r\n\r\n\/$/);
    const busy = connect(at);
    busy.write('GET /pending HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n');
    const res = await pending.promise;

    await checked(server, at, kExpired);
    res.end('answered');
    assert.match(await busy.done, /\r\n\r\nanswered$/);
    idle.write('GET /again HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n');
    assert.match(await idle.done, /\r\n\r\n\/again$/);
    await stop(server);
  });
}

test('keepAliveTimeout closes idle connections only', async () => {
  const kLarge = 16 * 1024 * 1024;
  const { server, at } = await start(common.mustCall((req, res) => {
    if (req.url === '/large') return res.end(Buffer.alloc(kLarge, 'a'));
    res.end(req.url);
  }, 3));
  const idle = connect(at);
  idle.write(get);
  await idle.until(/\r\n\r\n\/$/);
  // A request that is arriving.
  const arriving = connect(at);
  arriving.write('GET /arriving HTTP/1.1\r\n');
  // A response that is being written.
  const slow = net.connect(...at);
  slow.pause();
  slow.write('GET /large HTTP/1.1\r\nHost: x\r\n\r\n');
  await settled(at);
  await settled(at);

  server.keepAliveTimeoutBuffer = 0;
  server.keepAliveTimeout = 1;
  assert.match(await idle.done, /\r\n\r\n\/$/);
  server.keepAliveTimeout = 0;

  arriving.write('Host: x\r\nConnection: close\r\n\r\n');
  assert.match(await arriving.done, /\r\n\r\n\/arriving$/);
  let length = 0;
  slow.on('data', (chunk) => {
    length += chunk.length;
    if (length > kLarge) slow.destroy();
  });
  slow.resume();
  await new Promise((resolve) => slow.on('close', resolve));
  assert.ok(length > kLarge);
  await stop(server);
});

test('connections that are closing', async () => {
  const kLarge = 16 * 1024 * 1024;
  const { server, at } = await start(common.mustCall((req, res) => {
    res.setHeader('Connection', 'close');
    res.end(Buffer.alloc(kLarge, 'a'));
  }));
  const slow = net.connect(...at);
  slow.pause();
  slow.write('GET /large HTTP/1.1\r\nHost: x\r\n\r\n');
  await settled(at);
  await checked(server, at, {
    ...kExpired,
    keepAliveTimeout: 1,
    keepAliveTimeoutBuffer: 0,
  });
  let length = 0;
  slow.on('data', (chunk) => { length += chunk.length; });
  slow.resume();
  await new Promise((resolve) => slow.on('close', resolve));
  assert.ok(length > kLarge);
  await stop(server);
});

(async () => {
  for (const { name, fn, options } of tests) {
    if (options?.skip) continue;
    try {
      await fn();
    } catch (err) {
      err.message = `${name}: ${err.message}`;
      throw err;
    }
  }
})().then(common.mustCall());
