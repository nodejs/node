'use strict';
const common = require('../common');
const assert = require('assert');
const http = require('http');
const net = require('net');

// The net.Socket API of the sockets and upgrade streams of batched servers.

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

// Writes to a raw connection and resolves with everything received until the
// connection closes.
function raw(port, write) {
  return new Promise((resolve) => {
    const socket = net.connect(port, '127.0.0.1');
    let received = '';
    socket.setEncoding('latin1');
    socket.on('data', (chunk) => { received += chunk; });
    socket.on('error', () => {});
    socket.on('close', () => resolve(received));
    socket.on('connect', () => write(socket));
  });
}

const get = 'GET / HTTP/1.1\r\nHost: x\r\n\r\n';
const upgrade = 'POST / HTTP/1.1\r\nHost: x\r\nUpgrade: echo\r\n' +
                'Connection: Upgrade\r\nContent-Length: 1\r\n\r\n.';
const switching = 'HTTP/1.1 101 Switching Protocols\r\nUpgrade: echo\r\n' +
                  'Connection: Upgrade\r\n\r\n';

const tests = [];
function test(name, fn) {
  tests.push({ name, fn });
}

test('sockets report the state of the connection', async () => {
  let socket;
  const { server, port } = await start(common.mustCall((req, res) => {
    socket = req.socket;
    assert.strictEqual(socket._handle, null);
    socket._handle = {};
    assert.strictEqual(socket._handle, null);
    assert.strictEqual(socket.destroyed, false);
    assert.strictEqual(socket.closed, false);
    assert.strictEqual(socket.pending, false);
    assert.strictEqual(socket.connecting, false);
    assert.strictEqual(socket._connecting, false);
    assert.strictEqual(socket.readyState, 'open');
    assert.strictEqual(socket.readable, true);
    assert.strictEqual(socket.readableEnded, false);
    assert.strictEqual(socket.readableFlowing, true);
    assert.strictEqual(socket.readableLength, 0);
    assert.strictEqual(socket.isPaused(), false);
    assert.strictEqual(socket.writable, true);
    assert.strictEqual(socket.writableEnded, false);
    assert.strictEqual(socket.writableFinished, false);
    assert.strictEqual(socket.writableNeedDrain, false);
    assert.strictEqual(socket.writableLength, 0);
    assert.strictEqual(socket.bufferSize, 0);
    assert.strictEqual(socket.errored, null);
    assert.strictEqual(socket.bytesWritten, 0);
    assert.strictEqual(socket.remoteAddress, '127.0.0.1');
    assert.strictEqual(socket.remoteFamily, 'IPv4');
    assert.strictEqual(socket.localFamily, 'IPv4');
    assert.deepStrictEqual(socket.address(), {
      address: '127.0.0.1',
      family: 'IPv4',
      port,
    });

    // Not a TLS connection.
    assert.strictEqual(socket.encrypted, undefined);
    assert.strictEqual(socket._secureEstablished, undefined);
    assert.strictEqual(socket.authorized, false);
    assert.strictEqual(socket.authorizationError, undefined);
    assert.strictEqual(socket.alpnProtocol, undefined);
    assert.strictEqual(socket.getPeerCertificate(), undefined);
    assert.strictEqual(socket.getProtocol(), undefined);
    assert.strictEqual(socket.getCipher(), undefined);
    assert.strictEqual(socket.isSessionReused(), false);

    assert.strictEqual(socket.setNoDelay(), socket);
    assert.strictEqual(socket.setNoDelay(false), socket);
    assert.strictEqual(socket.setKeepAlive(), socket);
    assert.strictEqual(socket.setKeepAlive(true, 1000), socket);
    assert.strictEqual(socket.ref(), socket);
    assert.strictEqual(socket.unref(), socket);
    socket._unrefTimer();
    assert.throws(() => socket.setEncoding('utf8'), {
      code: 'ERR_HTTP_SOCKET_ENCODING',
    });

    res.on('finish', common.mustCall(() => {
      assert.strictEqual(socket.bytesWritten > 0, true);
      socket.bytesWritten = 0;
      assert.strictEqual(socket.bytesWritten, 0);
    }));
    res.end('ok');
  }));
  const response = await fetch(`http://127.0.0.1:${port}/`);
  assert.strictEqual(await response.text(), 'ok');
  await stop(server);
  assert.strictEqual(socket.destroyed, true);
  assert.strictEqual(socket.closed, true);
  assert.strictEqual(socket.readyState, 'closed');
  // The addresses stay available.
  assert.strictEqual(socket.remoteAddress, '127.0.0.1');
  assert.strictEqual(socket.localPort, port);
});

test('addresses that were never read are gone with the server', async () => {
  let socket;
  const { server, port } = await start(common.mustCall((req, res) => {
    socket = req.socket;
    res.end('ok');
  }));
  const response = await fetch(`http://127.0.0.1:${port}/`);
  assert.strictEqual(await response.text(), 'ok');
  await stop(server);
  assert.strictEqual(socket.remoteAddress, undefined);
  assert.strictEqual(socket.localPort, undefined);
  assert.deepStrictEqual(socket.address(), {});
});

test('socket listeners are added and removed like on any emitter', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    const socket = req.socket;
    const order = [];
    const first = () => order.push('first');
    const second = () => order.push('second');
    assert.strictEqual(socket.addListener('custom', second), socket);
    assert.strictEqual(socket.prependListener('custom', first), socket);
    socket.emit('custom');
    assert.deepStrictEqual(order, ['first', 'second']);
    assert.strictEqual(socket.off('custom', first), socket);
    socket.off('custom', second);
    assert.strictEqual(socket.listenerCount('custom'), 0);
    res.end('ok');
  }));
  const response = await fetch(`http://127.0.0.1:${port}/`);
  assert.strictEqual(await response.text(), 'ok');
  await stop(server);
});

test('responses written to the socket are sent as they are', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    const socket = req.socket;
    if (req.url === '/end-callback') {
      socket.write('HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok',
                   common.mustCall());
      assert.strictEqual(socket.end(common.mustCall()), socket);
      assert.strictEqual(socket.readyState, 'readOnly');
      assert.strictEqual(socket.writableEnded, true);
      // Writes after end() are dropped.
      assert.strictEqual(socket.write('dropped', common.mustCall()), false);
    } else if (req.url === '/end-data') {
      socket.write('HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\n', 'latin1');
      socket.end('6f6b', 'hex', common.mustCall());
    } else if (req.url === '/end-data-callback') {
      socket.end('HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok',
                 common.mustCall());
    } else {
      socket.write('HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok');
      socket.destroySoon();
    }
  }, 4));
  for (const path of ['end-callback', 'end-data', 'end-data-callback',
                      'destroy-soon']) {
    const text = await raw(port, (socket) => {
      socket.write(`GET /${path} HTTP/1.1\r\nHost: x\r\n\r\n`);
    });
    assert.strictEqual(text, 'HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok',
                       path);
  }
  await stop(server);
});

test('large latin1 strings are written byte for byte', async () => {
  const body = '\u00e9'.repeat(32 * 1024);
  const { server, port } = await start(common.mustCall((req) => {
    const socket = req.socket;
    socket.write('HTTP/1.1 200 OK\r\nConnection: close\r\n' +
                 `Content-Length: ${body.length * 2}\r\n\r\n`, 'latin1');
    socket.write(body, 'latin1');
    socket.end(body, 'binary');
  }));
  const response = await fetch(`http://127.0.0.1:${port}/`);
  const received = Buffer.from(await response.arrayBuffer());
  assert.strictEqual(received.length, body.length * 2);
  assert.strictEqual(received.latin1Slice(), body + body);
  await stop(server);
});

test('resetAndDestroy() resets the connection', async () => {
  const { server, port } = await start(common.mustCall((req) => {
    const socket = req.socket;
    assert.strictEqual(socket.resetAndDestroy(), socket);
    assert.strictEqual(socket.destroyed, true);
    assert.strictEqual(socket.write('dropped', common.mustCall()), false);
  }));
  const { promise, resolve } = Promise.withResolvers();
  const client = net.connect(port, '127.0.0.1', () => client.write(get));
  client.on('error', common.mustCall((err) => {
    assert.strictEqual(err.code, 'ECONNRESET');
  }));
  client.on('close', resolve);
  await promise;
  await stop(server);
});

test('large writes to the socket wait for the client', async () => {
  const body = Buffer.alloc(8 * 1024 * 1024, 'x');
  const { server, port } = await start(common.mustCall((req) => {
    const socket = req.socket;
    socket.write('HTTP/1.1 200 OK\r\nConnection: close\r\n' +
                 `Content-Length: ${body.length}\r\n\r\n`);
    assert.strictEqual(socket.write(body), false);
    assert.strictEqual(socket.writableNeedDrain, true);
    socket.on('drain', common.mustCall(() => {
      assert.strictEqual(socket.writableNeedDrain, false);
      socket.end();
    }));
  }));
  const response = await fetch(`http://127.0.0.1:${port}/`);
  assert.strictEqual((await response.arrayBuffer()).byteLength, body.length);
  await stop(server);
});

test('corked sockets hold their bytes until uncork()', async () => {
  const head = 'HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n';
  const body = Buffer.alloc(256 * 1024, 'x');
  const { server, port } = await start(common.mustCall((req) => {
    const socket = req.socket;
    socket.cork();
    assert.strictEqual(socket.writableCorked, 1);
    assert.strictEqual(socket.write(head), true);
    assert.strictEqual(socket.write(body), false);
    assert.strictEqual(socket.writableLength, head.length + body.length);
    socket.uncork();
    assert.strictEqual(socket.writableCorked, 0);
    socket.end();
  }));
  const response = await fetch(`http://127.0.0.1:${port}/`);
  assert.strictEqual((await response.arrayBuffer()).byteLength, body.length);
  await stop(server);
});

test('responses with a known length wait for the client', async () => {
  const body = Buffer.alloc(8 * 1024 * 1024, 'x');
  const { server, port } = await start(common.mustCall((req, res) => {
    res.setHeader('Content-Length', body.length + 1);
    assert.strictEqual(res.write(body), false);
    res.on('drain', common.mustCall(() => res.end('!')));
  }));
  const response = await fetch(`http://127.0.0.1:${port}/`);
  assert.strictEqual((await response.arrayBuffer()).byteLength,
                     body.length + 1);
  await stop(server);
});

test('socket timeouts take a callback', async () => {
  const { promise, resolve } = Promise.withResolvers();
  const { server, port } = await start(common.mustCall((req, res) => {
    const socket = req.socket;
    assert.throws(() => socket.setTimeout(-1), { code: 'ERR_OUT_OF_RANGE' });
    assert.throws(() => socket.setTimeout('1'), {
      code: 'ERR_INVALID_ARG_TYPE',
    });
    const removed = common.mustNotCall();
    socket.setTimeout(1000, removed);
    assert.strictEqual(socket.timeout, 1000);
    assert.strictEqual(socket.listenerCount('timeout'), 1);
    // A timeout of 0 removes the callback.
    assert.strictEqual(socket.setTimeout(0, removed), socket);
    assert.strictEqual(socket.timeout, 0);
    assert.strictEqual(socket.listenerCount('timeout'), 0);

    // The response has a 'timeout' listener, so the socket stays open.
    res.on('timeout', common.mustCall((timedOut) => {
      assert.strictEqual(timedOut, socket);
    }));
    socket.setTimeout(50, common.mustCall(() => {
      assert.strictEqual(socket.destroyed, false);
      res.end('late');
      resolve();
    }));
  }));
  const response = await fetch(`http://127.0.0.1:${port}/`);
  assert.strictEqual(await response.text(), 'late');
  await promise;
  await stop(server);
});

test('idle keep-alive connections use the keep-alive timeout', async () => {
  let socket;
  const { server, port } = await start(common.mustCall((req, res) => {
    socket = req.socket;
    // Back to the socket timeout while a request is in flight.
    assert.strictEqual(socket.timeout, 30000);
    res.on('finish', common.mustCall(() => {
      assert.strictEqual(socket.timeout, 2000 + 500);
    }));
    res.end('ok');
  }, 2), { keepAliveTimeout: 2000, keepAliveTimeoutBuffer: 500 });
  server.timeout = 30000;
  assert.strictEqual(server.keepAliveTimeout, 2000);
  assert.strictEqual(server.keepAliveTimeoutBuffer, 500);
  const agent = new http.Agent({ keepAlive: true, maxSockets: 1 });
  for (let i = 0; i < 2; i++) {
    const body = await new Promise((resolve) => {
      http.get({ port, agent }, (res) => {
        let data = '';
        res.setEncoding('latin1');
        res.on('data', (chunk) => { data += chunk; });
        res.on('end', () => resolve(data));
      });
    });
    assert.strictEqual(body, 'ok');
  }
  agent.destroy();
  await stop(server);
});

test('pipelined responses are aborted when the client goes away', async () => {
  const { promise, resolve } = Promise.withResolvers();
  const responses = [];
  let client;
  const { server, port } = await start(common.mustCall((req, res) => {
    responses.push(res);
    if (responses.length < 2) return;
    // The second response waits for the first one, which never comes.
    assert.strictEqual(responses[1].socket, null);
    let closed = 0;
    for (const response of responses) {
      response.on('close', common.mustCall(() => {
        if (++closed === 2) resolve();
      }));
    }
    client.destroy();
  }, 2));
  client = net.connect(port, '127.0.0.1', () => client.write(get + get));
  await promise;
  assert.strictEqual(responses[0].destroyed, true);
  assert.strictEqual(responses[1].destroyed, true);
  await stop(server);
});

test('upgrade streams have the socket methods', async () => {
  const { server, port } = await start(common.mustNotCall());
  server.on('upgrade', common.mustCall((req, stream) => {
    assert.strictEqual(stream instanceof net.Socket, false);
    assert.strictEqual(stream.remoteAddress, '127.0.0.1');
    assert.deepStrictEqual(stream.address(), {
      address: '127.0.0.1',
      port,
    });
    assert.strictEqual(stream.setNoDelay(), stream);
    assert.strictEqual(stream.setKeepAlive(true, 1000), stream);
    assert.strictEqual(stream.setKeepAlive(), stream);
    assert.strictEqual(stream.ref(), stream);
    assert.strictEqual(stream.unref(), stream);
    req.resume();
    stream.write(switching);
    // Nothing more comes from the client.
    assert.strictEqual(stream.setTimeout(50, common.mustCall(() => {
      stream.end('timed out');
    })), stream);
    stream.resume();
  }));
  const text = await raw(port, (socket) => socket.write(upgrade));
  assert.strictEqual(text, `${switching}timed out`);
  await stop(server);
});

test('upgrade streams apply backpressure in both directions', async () => {
  const size = 8 * 1024 * 1024;
  const { promise, resolve } = Promise.withResolvers();
  const { server, port } = await start(common.mustNotCall());
  server.on('upgrade', common.mustCall((req, stream) => {
    req.resume();
    stream.write(switching);
    resolve(stream);
  }));
  let received = 0;
  const client = net.connect(port, '127.0.0.1', () => {
    client.write(upgrade);
    client.write(Buffer.alloc(size, 'c'));
  });
  client.on('data', (chunk) => { received += chunk.length; });
  const closed = new Promise((resolve) => client.on('close', resolve));
  const stream = await promise;

  // Nothing reads the stream, so it fills up and stops the connection.
  while (stream.readableLength < stream.readableHighWaterMark) {
    await new Promise(setImmediate);
  }
  let read = 0;
  await new Promise((resolve) => {
    stream.on('data', (chunk) => {
      read += chunk.length;
      if (read === size) resolve();
    });
  });
  // The body of the upgrade request counts too.
  assert.strictEqual(stream.bytesRead, size + 1);

  // The callback of a write runs once the client has taken the bytes.
  stream.write(Buffer.alloc(size, 's'), common.mustCall(() => stream.end()));
  await closed;
  assert.strictEqual(received, switching.length + size);
  assert.strictEqual(stream.bytesWritten, switching.length + size);
  await stop(server);
});

const getAndClose = 'GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n';
const upgradeWithoutBody = 'GET / HTTP/1.1\r\nHost: x\r\nUpgrade: echo\r\n' +
                           'Connection: Upgrade\r\n\r\n';

test('socket methods that need a handle are not implemented', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    for (const method of ['setTypeOfService', 'getTypeOfService']) {
      assert.throws(() => req.socket[method](0), {
        code: 'ERR_METHOD_NOT_IMPLEMENTED',
        message: `The ${method} method is not implemented`,
      });
    }
    res.end('ok');
  }));
  assert.match(await raw(port, (socket) => socket.write(getAndClose)), /ok$/);
  await stop(server);
});

test("the socket of 'connection' closes when it is handed over", async () => {
  for (const request of [upgradeWithoutBody, upgrade]) {
    const { server, port } = await start(common.mustNotCall());
    let announced;
    let closed = false;
    const onClose = common.mustCall((hadError) => {
      assert.strictEqual(hadError, false);
      closed = true;
    });
    server.on('connection', common.mustCall((socket) => {
      announced = socket;
      socket.on('close', onClose);
    }));
    server.on('upgrade', common.mustCall((req, stream) => {
      assert.notStrictEqual(stream, announced);
      assert.strictEqual(closed, true);
      assert.strictEqual(announced.destroyed, true);
      assert.strictEqual(announced.readable, false);
      assert.strictEqual(announced.writable, false);
      req.resume();
      stream.end(switching);
    }));
    assert.strictEqual(await raw(port, (socket) => socket.write(request)),
                       switching);
    await stop(server);
  }
});

test('child processes do not inherit handed over connections', async () => {
  const { spawn } = require('child_process');
  const { server, port } = await start(common.mustNotCall());
  let child;
  server.on('upgrade', common.mustCall((req, stream) => {
    child = spawn(process.execPath, ['-e', 'process.stdin.resume()'],
                  { stdio: ['pipe', 'ignore', 'ignore'] });
    // A copy of the descriptor in the child would keep the connection open
    // after this process closes it.
    child.on('spawn', common.mustCall(() => {
      stream.write(switching, common.mustCall(() => stream.destroy()));
    }));
  }));
  assert.strictEqual(
    await raw(port, (socket) => socket.write(upgradeWithoutBody)), switching);
  const exited = new Promise((resolve) => child.on('exit', resolve));
  child.stdin.end();
  await exited;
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
