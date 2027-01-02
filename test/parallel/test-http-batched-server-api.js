// Flags: --expose-internals
'use strict';
const common = require('../common');
const assert = require('assert');
const dns = require('dns');
const net = require('net');
const { checkSupportReusePort } = require('../common/net');
const {
  createBatchedServer,
  symbols: { kHandle },
} = require('internal/http/batched');

// The request, response and server API of the internal batched server.

async function start(handler, options) {
  const server = createBatchedServer(options, handler);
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
// resolves with everything the server sends until the connection closes.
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

test('response headers are read, replaced, appended and removed', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    assert.strictEqual(res.setHeader('X-A', '1'), res);
    res.setHeader('x-a', '2');
    assert.strictEqual(res.getHeader('X-A'), '2');
    assert.strictEqual(res.hasHeader('x-A'), true);
    assert.strictEqual(res.hasHeader('x-b'), false);
    assert.strictEqual(res.getHeader('x-b'), undefined);

    assert.strictEqual(res.appendHeader('X-B', 'one'), res);
    res.appendHeader('x-b', 'two');
    res.appendHeader('x-b', ['three', 'four']);
    assert.deepStrictEqual(res.getHeader('x-b'), ['one', 'two', 'three', 'four']);

    res.setHeader('X-Gone', 'yes');
    res.removeHeader('x-gone');
    res.removeHeader('x-never-set');
    assert.deepStrictEqual(res.getHeaderNames(), ['x-a', 'x-b']);
    assert.deepStrictEqual(res.getHeaders(), {
      '__proto__': null,
      'x-a': '2',
      'x-b': ['one', 'two', 'three', 'four'],
    });

    res.flushHeaders();
    assert.strictEqual(res.headersSent, true);
    assert.throws(() => res.setHeader('x-c', '1'), {
      code: 'ERR_HTTP_HEADERS_SENT',
    });
    assert.throws(() => res.appendHeader('x-c', '1'), {
      code: 'ERR_HTTP_HEADERS_SENT',
    });
    assert.throws(() => res.removeHeader('x-a'), {
      code: 'ERR_HTTP_HEADERS_SENT',
    });
    assert.throws(() => res.writeHead(200), { code: 'ERR_HTTP_HEADERS_SENT' });
    res.end();
  }));
  const text = await raw(port, getAndClose);
  assert.match(text, /\r\nx-a: 2\r\n/);
  assert.match(text, /\r\nX-B: one\r\nX-B: two\r\nX-B: three\r\nX-B: four\r\n/);
  assert.doesNotMatch(text, /x-gone/i);
  await stop(server);
});

test('writeHead() takes headers as an object or as a flat array', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    if (req.url === '/object') {
      assert.strictEqual(res.writeHead(201, { 'X-From': 'object' }), res);
      res.end();
    } else if (req.url === '/array') {
      res.writeHead(202, 'Fine', ['X-From', 'array', 'X-From', 'twice']);
      res.end();
    } else if (req.url === '/unknown') {
      res.writeHead(299);
      res.end();
    } else {
      assert.throws(() => res.writeHead(99), {
        code: 'ERR_HTTP_INVALID_STATUS_CODE',
      });
      assert.throws(() => res.writeHead('200'), {
        code: 'ERR_HTTP_INVALID_STATUS_CODE',
      });
      res.end();
    }
  }, 4));
  const text = await raw(port,
                         'GET /object HTTP/1.1\r\nHost: x\r\n\r\n' +
                         'GET /array HTTP/1.1\r\nHost: x\r\n\r\n' +
                         'GET /unknown HTTP/1.1\r\nHost: x\r\n\r\n' +
                         'GET /invalid HTTP/1.1\r\nHost: x\r\n' +
                         'Connection: close\r\n\r\n');
  const [, object, array, unknown, invalid] = text.split('HTTP/1.1 ');
  assert.match(object, /^201 Created\r\nX-From: object\r\n/);
  assert.match(array, /^202 Fine\r\nX-From: array\r\nX-From: twice\r\n/);
  assert.match(unknown, /^299 unknown\r\n/);
  assert.match(invalid, /^200 OK\r\n/);
  await stop(server);
});

test('an invalid statusCode produces a 500 response', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.statusCode = 1000;
    res.end('never sent');
  }));
  server.on('error', common.mustCall((err) => {
    assert.strictEqual(err.code, 'ERR_HTTP_INVALID_STATUS_CODE');
  }));
  const response = await fetch(`http://127.0.0.1:${port}/`);
  assert.strictEqual(response.status, 500);
  assert.strictEqual(await response.text(), 'Internal Server Error');
  await stop(server);
});

test('Date, Connection and Transfer-Encoding set by the user are kept', async () => {
  const date = 'Thu, 01 Jan 1970 00:00:00 GMT';
  const { server, port } = await start(common.mustCall((req, res) => {
    if (req.url === '/date') {
      res.setHeader('Date', date);
      res.setHeader('Connection', 'keep-alive');
      res.end('dated');
    } else if (req.url === '/no-date') {
      res.sendDate = false;
      res.end('undated');
    } else if (req.url === '/chunked') {
      res.setHeader('Transfer-Encoding', 'chunked');
      res.end('hello');
    } else {
      res.setHeader('Connection', 'close');
      res.end('last');
    }
  }, 4));
  const text = await raw(port,
                         'GET /date HTTP/1.1\r\nHost: x\r\n\r\n' +
                         'GET /no-date HTTP/1.1\r\nHost: x\r\n\r\n' +
                         'GET /chunked HTTP/1.1\r\nHost: x\r\n\r\n' +
                         'GET /close HTTP/1.1\r\nHost: x\r\n\r\n');
  const [, dated, undated, chunked, last] = text.split('HTTP/1.1 ');
  assert.strictEqual(dated.match(/date: /ig).length, 1);
  assert.ok(dated.includes(`Date: ${date}\r\n`));
  assert.strictEqual(dated.match(/connection: /ig).length, 1);
  assert.doesNotMatch(undated, /date: /i);
  assert.strictEqual(chunked.match(/transfer-encoding: /ig).length, 1);
  assert.doesNotMatch(chunked, /content-length/i);
  assert.match(chunked, /\r\n\r\n5\r\nhello\r\n0\r\n\r\n$/);
  // The server closes the connection, as the response says.
  assert.strictEqual(last.match(/connection: /ig).length, 1);
  assert.match(last, /\r\nConnection: close\r\n/);
  assert.match(last, /\r\n\r\nlast$/);
  await stop(server);
});

test('write() and end() take an encoding and a callback', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    if (req.url === '/write') {
      res.write('68656c', 'hex', common.mustCall());
      res.write('lo', common.mustCall());
      res.end(common.mustCall());
    } else if (req.url === '/end') {
      res.end('776f726c64', 'hex', common.mustCall());
    } else {
      res.end('!', common.mustCall(() => {
        // Ending twice only runs the callback.
        assert.strictEqual(res.end('ignored', common.mustCall()), res);
      }));
    }
  }, 3));
  const base = `http://127.0.0.1:${port}`;
  assert.strictEqual(await (await fetch(`${base}/write`)).text(), 'hello');
  assert.strictEqual(await (await fetch(`${base}/end`)).text(), 'world');
  assert.strictEqual(await (await fetch(`${base}/callback`)).text(), '!');
  await stop(server);
});

test('write() after end() reports ERR_STREAM_WRITE_AFTER_END', async () => {
  const { promise, resolve } = Promise.withResolvers();
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end('done');
    res.on('error', common.mustCall((err) => {
      assert.strictEqual(err.code, 'ERR_STREAM_WRITE_AFTER_END');
      resolve();
    }));
    assert.strictEqual(res.write('late', common.mustCall((err) => {
      assert.strictEqual(err.code, 'ERR_STREAM_WRITE_AFTER_END');
    })), false);
  }));
  const response = await fetch(`http://127.0.0.1:${port}/`);
  assert.strictEqual(await response.text(), 'done');
  await promise;
  await stop(server);
});

test('destroy() closes the connection and emits error and close', async () => {
  const { promise, resolve } = Promise.withResolvers();
  const error = new Error('gone');
  const { server, port } = await start(common.mustCall((req, res) => {
    res.on('error', common.mustCall((err) => assert.strictEqual(err, error)));
    res.on('close', common.mustCall(resolve));
    assert.strictEqual(res.destroy(error), res);
    assert.strictEqual(res.destroyed, true);
    // Neither a second destroy() nor end() does anything more.
    assert.strictEqual(res.destroy(new Error('ignored')), res);
    res.end('never sent');
  }));
  assert.strictEqual(await raw(port, get), '');
  await promise;
  await stop(server);
});

test('destroy() after end() leaves the response alone', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end('complete');
    res.on('close', common.mustCall());
    res.destroy();
  }));
  const response = await fetch(`http://127.0.0.1:${port}/`);
  assert.strictEqual(await response.text(), 'complete');
  await stop(server);
});

test('a handler throwing after the head was sent aborts the response', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.setHeader('Content-Length', 10);
    res.write('part');
    throw new Error('boom');
  }));
  server.on('error', common.mustCall((err) => {
    assert.strictEqual(err.message, 'boom');
  }));
  const text = await raw(port, get);
  assert.doesNotMatch(text, /Internal Server Error/);
  assert.doesNotMatch(text, /^HTTP\/1\.1 500/);
  await stop(server);
});

test('throwing data and end listeners produce a 500 response', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    req.on(req.url.slice(1), common.mustCall(() => {
      throw new Error(req.url);
    }));
  }, 2));
  server.on('error', common.mustCall((err) => {
    assert.match(err.message, /^\/(data|end)$/);
  }, 2));
  for (const event of ['data', 'end']) {
    const response = await fetch(`http://127.0.0.1:${port}/${event}`, {
      method: 'POST',
      body: 'payload',
    });
    assert.strictEqual(response.status, 500);
    assert.strictEqual(await response.text(), 'Internal Server Error');
  }
  await stop(server);
});

test('a throwing aborted listener is an uncaught exception', async () => {
  const { promise, resolve } = Promise.withResolvers();
  const error = new Error('in aborted');
  const { server, port } = await start(common.mustCall((req) => {
    req.on('aborted', common.mustCall(() => { throw error; }));
  }));
  process.once('uncaughtException', common.mustCall((err) => {
    assert.strictEqual(err, error);
    resolve();
  }));
  const socket = net.connect(port, '127.0.0.1', () => {
    socket.write('POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 100\r\n\r\nabc',
                 () => setImmediate(() => socket.destroy()));
  });
  await promise;
  await stop(server);
});

test('request headers can be replaced', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    assert.strictEqual(req.headers['x-test'], 'yes');
    const replaced = { replaced: 'yes' };
    req.headers = replaced;
    assert.strictEqual(req.headers, replaced);
    res.end();
  }));
  const response = await fetch(`http://127.0.0.1:${port}/`, {
    headers: { 'x-test': 'yes' },
  });
  assert.strictEqual(response.status, 200);
  await stop(server);
});

test('many chunks written in one turn are all sent', async () => {
  const chunk = 'x'.repeat(15000);
  const count = 100;
  const { server, port } = await start(common.mustCall((req, res) => {
    for (let i = 0; i < count; i++) res.write(chunk);
    res.end();
  }, 2));
  // Twice: the second response is written after the first one grew the
  // buffer of the batch.
  for (let i = 0; i < 2; i++) {
    const response = await fetch(`http://127.0.0.1:${port}/`);
    assert.strictEqual(await response.text(), chunk.repeat(count));
  }
  await stop(server);
});

test('the request listener can be the only argument', async () => {
  const server = createBatchedServer(common.mustCall((req, res) => {
    res.end('ok');
  }));
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const response = await fetch(`http://127.0.0.1:${server.address().port}/`);
  assert.strictEqual(await response.text(), 'ok');
  await stop(server);

  assert.throws(() => createBatchedServer('options'), {
    code: 'ERR_INVALID_ARG_TYPE',
  });
  assert.throws(() => createBatchedServer({}, 'listener'), {
    code: 'ERR_INVALID_ARG_TYPE',
  });
});

test('timeouts can be changed before and while listening', async () => {
  const server = createBatchedServer({ keepAliveTimeout: 1, headersTimeout: 2 });
  assert.strictEqual(server.keepAliveTimeout, 1);
  assert.strictEqual(server.headersTimeout, 2);
  server.keepAliveTimeout = 3;
  server.headersTimeout = 60000;
  assert.strictEqual(server.keepAliveTimeout, 3);
  assert.strictEqual(server.headersTimeout, 60000);
  server.on('request', common.mustCall((req, res) => res.end('ok')));
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  server.keepAliveTimeout = 1;
  server.headersTimeout = 30000;

  // The idle connection is closed by the keep-alive timeout.
  const text = await raw(server.address().port, get);
  assert.match(text, /\r\n\r\nok$/);
  await stop(server);
});

test('ref(), unref() and closeIdleConnections()', async () => {
  const server = createBatchedServer(common.mustCall((req, res) => {
    res.end('ok');
  }));
  // Without a handle the calls only record the state.
  assert.strictEqual(server.unref(), server);
  assert.strictEqual(server.ref(), server);
  server.closeIdleConnections();
  server.closeAllConnections();
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  assert.strictEqual(server.unref(), server);
  assert.strictEqual(server.ref(), server);

  const closed = raw(server.address().port, get);
  // closeIdleConnections() ends the connection once its response is out.
  server.once('request', () => setImmediate(() => server.closeIdleConnections()));
  assert.match(await closed, /\r\n\r\nok$/);
  await stop(server);
});

test('an unref()ed server does not keep the process alive', async () => {
  const server = createBatchedServer(common.mustNotCall());
  server.unref();
  server.listen(0, '127.0.0.1');
  await new Promise((resolve) => server.once('listening', resolve));
  assert.strictEqual(typeof server.address().port, 'number');
});

test('close() on a server that is not listening', async () => {
  const server = createBatchedServer(common.mustNotCall());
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

test('listen() takes an AbortSignal', async () => {
  const server = createBatchedServer(common.mustNotCall());
  assert.throws(() => server.listen({ port: 0, signal: 'signal' }), {
    code: 'ERR_INVALID_ARG_TYPE',
  });

  const controller = new AbortController();
  await new Promise((resolve) => {
    server.listen({ port: 0, host: '127.0.0.1', signal: controller.signal },
                  resolve);
  });
  assert.strictEqual(server.listening, true);
  const closed = new Promise((resolve) => server.once('close', resolve));
  controller.abort();
  await closed;
  assert.strictEqual(server.listening, false);

  // An aborted signal closes the server before it listens.
  const aborted = createBatchedServer(common.mustNotCall());
  aborted.on('listening', common.mustNotCall());
  const { promise, resolve } = Promise.withResolvers();
  aborted.on('close', common.mustCall(resolve));
  aborted.listen({ port: 0, signal: AbortSignal.abort() });
  await promise;
  assert.strictEqual(aborted.listening, false);
});

test('listen() rejects handles without a descriptor', () => {
  const server = createBatchedServer(common.mustNotCall());
  assert.throws(() => server.listen({ handle: {} }), {
    code: 'ERR_INVALID_ARG_VALUE',
  });
  assert.throws(() => server.listen({ fd: -1 }), {
    code: 'ERR_INVALID_ARG_VALUE',
  });
  assert.strictEqual(server.listening, false);
});

test('listen() takes over the handle of a net.Server', async () => {
  if (common.isWindows) return;
  const tcp = net.createServer();
  await new Promise((resolve) => tcp.listen(0, '127.0.0.1', resolve));
  const { port } = tcp.address();
  const server = createBatchedServer(common.mustCall((req, res) => {
    res.end('ok');
  }));
  await new Promise((resolve) => server.listen({ handle: tcp }, resolve));
  assert.strictEqual(server.address().port, port);
  const response = await fetch(`http://127.0.0.1:${port}/`);
  assert.strictEqual(await response.text(), 'ok');
  await stop(server);
});

test('listen() applies the options of net.Server#listen()', async () => {
  if (common.isWindows) return;
  const fs = require('fs');
  const tmpdir = require('../common/tmpdir');
  tmpdir.refresh();
  const pipe = createBatchedServer(common.mustNotCall());
  await new Promise((resolve) => {
    pipe.listen({ path: common.PIPE, readableAll: true, writableAll: true },
                resolve);
  });
  const { mode } = fs.statSync(common.PIPE);
  assert.notStrictEqual(mode & fs.constants.S_IROTH, 0);
  assert.notStrictEqual(mode & fs.constants.S_IWOTH, 0);
  await stop(pipe);

  if (common.hasIPv6) {
    const v6 = createBatchedServer(common.mustNotCall());
    await new Promise((resolve) => {
      v6.listen({ port: 0, host: '::', ipv6Only: true }, resolve);
    });
    assert.strictEqual(v6.address().family, 'IPv6');
    await stop(v6);
  }

  const reusable = await checkSupportReusePort().then(() => true, () => false);
  if (reusable) {
    const first = createBatchedServer(common.mustNotCall());
    await new Promise((resolve) => {
      first.listen({ port: 0, host: '127.0.0.1', reusePort: true }, resolve);
    });
    const { port } = first.address();
    const second = createBatchedServer(common.mustNotCall());
    await new Promise((resolve) => {
      second.listen({ port, host: '127.0.0.1', reusePort: true }, resolve);
    });
    assert.strictEqual(second.address().port, port);
    await stop(first);
    await stop(second);
  }
});

test('listen() without a host accepts connections on any address', async () => {
  const server = createBatchedServer(common.mustCall((req, res) => {
    res.end('ok');
  }));
  await new Promise((resolve) => server.listen(resolve));
  const { port } = server.address();
  const response = await fetch(`http://127.0.0.1:${port}/`);
  assert.strictEqual(await response.text(), 'ok');
  await stop(server);
});

test('listen() resolves host names', async () => {
  const lookup = dns.lookup;
  const server = createBatchedServer(common.mustCall((req, res) => {
    res.end('ok');
  }));
  dns.lookup = common.mustCall((host, callback) => {
    assert.strictEqual(host, 'batched.test');
    process.nextTick(callback, null, '127.0.0.1', 4);
  });
  await new Promise((resolve) => server.listen(0, 'batched.test', resolve));
  assert.strictEqual(server.address().address, '127.0.0.1');
  const response = await fetch(`http://127.0.0.1:${server.address().port}/`);
  assert.strictEqual(await response.text(), 'ok');
  await stop(server);

  const failing = createBatchedServer(common.mustNotCall());
  const error = new Error('lookup failed');
  dns.lookup = common.mustCall((host, callback) => {
    process.nextTick(callback, error);
  });
  const { promise, resolve } = Promise.withResolvers();
  failing.on('listening', common.mustNotCall());
  failing.on('error', common.mustCall((err) => {
    assert.strictEqual(err, error);
    resolve();
  }));
  failing.listen(0, 'batched.test');
  await promise;
  dns.lookup = lookup;
});

test('listen() reports an address in use', async () => {
  const { server, port } = await start(common.mustNotCall());
  const second = createBatchedServer(common.mustNotCall());
  const { promise, resolve } = Promise.withResolvers();
  second.on('listening', common.mustNotCall());
  second.on('error', common.mustCall((err) => {
    assert.strictEqual(err.code, 'EADDRINUSE');
    assert.strictEqual(err.syscall, 'listen');
    assert.strictEqual(err.address, '127.0.0.1');
    assert.strictEqual(err.port, port);
    resolve();
  }));
  second.listen(port, '127.0.0.1');
  await promise;
  assert.strictEqual(second.listening, false);
  assert.strictEqual(second.address(), null);
  await stop(server);
});

test('listen() takes over the handle of a net.Server on a Unix socket', async () => {
  if (common.isWindows) return;
  const tmpdir = require('../common/tmpdir');
  tmpdir.refresh();
  const pipe = net.createServer(common.mustNotCall());
  await new Promise((resolve) => pipe.listen(common.PIPE, resolve));
  const server = createBatchedServer(common.mustCall((req, res) => {
    res.end('ok');
  }));
  await new Promise((resolve) => server.listen({ handle: pipe }, resolve));
  assert.strictEqual(server.address(), common.PIPE);
  assert.strictEqual(server.unref(), server);
  assert.strictEqual(server.ref(), server);
  const text = await new Promise((resolve) => {
    const socket = net.connect(common.PIPE);
    let received = '';
    socket.setEncoding('latin1');
    socket.on('data', (chunk) => { received += chunk; });
    socket.on('close', () => resolve(received));
    socket.write(getAndClose);
  });
  assert.match(text, /\r\n\r\nok$/);
  await stop(server);
});

test('listen() reports descriptors it cannot listen on', async () => {
  if (common.isWindows) return;
  const fs = require('fs');
  const listenError = common.mustCall((fd) => new Promise((resolve) => {
    const server = createBatchedServer(common.mustNotCall());
    server.on('listening', common.mustNotCall());
    server.on('error', common.mustCall((err) => {
      assert.strictEqual(err.syscall, 'listen');
      assert.strictEqual(server.listening, false);
      resolve(err.code);
    }));
    server.listen({ fd });
  }), 2);

  // Not a socket.
  const file = fs.openSync(__filename, 'r');
  assert.strictEqual(await listenError(file), 'EINVAL');
  fs.closeSync(file);

  // A descriptor that a handle of this event loop owns.
  const tcp = net.createServer();
  await new Promise((resolve) => tcp.listen(0, '127.0.0.1', resolve));
  assert.strictEqual(await listenError(tcp._handle.fd), 'EEXIST');
  await new Promise((resolve) => tcp.close(resolve));
});

test('HTTP/1.0 responses of unknown length end with the connection', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.write('a');
    res.end('b');
  }));
  const text = await raw(port,
                         'GET / HTTP/1.0\r\nConnection: keep-alive\r\n\r\n');
  assert.match(text, /^HTTP\/1\.1 200 OK\r\n/);
  assert.doesNotMatch(text, /transfer-encoding/i);
  assert.match(text, /\r\nConnection: close\r\n/);
  assert.match(text, /\r\n\r\nab$/);
  await stop(server);
});

test('more pipelined requests than are parsed ahead', async () => {
  const count = 100;
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end(req.url);
  }, count));
  let request = '';
  for (let i = 0; i < count; i++) {
    request += `GET /${i} HTTP/1.1\r\nHost: x\r\n` +
               `${i === count - 1 ? 'Connection: close\r\n' : ''}\r\n`;
  }
  const text = await raw(port, request);
  const bodies = text.split('HTTP/1.1 ').slice(1)
    .map((response) => response.slice(response.indexOf('\r\n\r\n') + 4));
  assert.deepStrictEqual(bodies,
                         Array.from({ length: count }, (_, i) => `/${i}`));
  await stop(server);
});

test('listen() reports a Unix socket path in use', async () => {
  if (common.isWindows) return;
  const tmpdir = require('../common/tmpdir');
  tmpdir.refresh();
  const first = createBatchedServer(common.mustNotCall());
  await new Promise((resolve) => first.listen(common.PIPE, resolve));
  const second = createBatchedServer(common.mustNotCall());
  const { promise, resolve } = Promise.withResolvers();
  second.on('listening', common.mustNotCall());
  second.on('error', common.mustCall((err) => {
    assert.strictEqual(err.code, 'EADDRINUSE');
    assert.strictEqual(err.syscall, 'listen');
    assert.strictEqual(err.address, common.PIPE);
    resolve();
  }));
  second.listen(common.PIPE);
  await promise;
  assert.strictEqual(second.listening, false);
  await stop(first);
});

test('chunk extensions that are too long get a 413 reply', async () => {
  const { server, port } = await start(common.mustCallAtLeast((req) => {
    req.resume();
  }, 0));
  const text = await raw(port,
                         'POST / HTTP/1.1\r\nHost: x\r\n' +
                         'Transfer-Encoding: chunked\r\n\r\n' +
                         `1;${'a'.repeat(20000)}`);
  assert.match(text,
               /^HTTP\/1\.1 413 Payload Too Large\r\nConnection: close\r\n\r\n$/);
  await stop(server);
});

test('request heads that take too long get a 408 reply', async () => {
  const { server, port } = await start(common.mustNotCall(), {
    headersTimeout: 50,
  });
  const text = await raw(port, 'GET / HTTP/1.1\r\nHost: x\r\n');
  assert.match(text,
               /^HTTP\/1\.1 408 Request Timeout\r\nConnection: close\r\n\r\n$/);
  await stop(server);
});

test('the Date header is the current time', async () => {
  const { server, port } = await start(common.mustCall((req, res) => res.end()));
  const before = Date.now();
  const date = /\r\nDate: (.*)\r\n/.exec(await raw(port, getAndClose))[1];
  assert.strictEqual(new Date(date).toUTCString(), date);
  // The header has a resolution of one second.
  assert.ok(Date.parse(date) >= before - 1000, date);
  assert.ok(Date.parse(date) <= Date.now(), date);
  await stop(server);
});

test('responses without a body and with the framing of the user', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    switch (req.url) {
      case '/head-chunked':
        res.setHeader('Transfer-Encoding', 'chunked');
        res.end('x');
        break;
      case '/length':
        res.setHeader('Content-Length', '5');
        res.end('hello');
        break;
      case '/head-stream':
        res.writeHead(200);
        res.write('x');
        res.end();
        break;
      case '/chunked-stream':
        res.setHeader('Transfer-Encoding', 'chunked');
        res.write('ab');
        res.end();
        break;
      case '/informational':
        res.statusCode = 102;
        res.end('x');
        break;
    }
  }, 5));
  const request = (method, path) => raw(
    port, `${method} ${path} HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n`);
  const parts = (text) => {
    const end = text.indexOf('\r\n\r\n');
    return { head: text.slice(0, end), body: text.slice(end + 4) };
  };

  let { head, body } = parts(await request('HEAD', '/head-chunked'));
  assert.match(head, /\r\nTransfer-Encoding: chunked\r\n/);
  assert.doesNotMatch(head, /Content-Length/);
  assert.strictEqual(body, '');

  ({ head, body } = parts(await request('GET', '/length')));
  assert.strictEqual(head.match(/Content-Length: 5/g).length, 1);
  assert.strictEqual(body, 'hello');

  ({ head, body } = parts(await request('HEAD', '/head-stream')));
  assert.doesNotMatch(head, /Transfer-Encoding|Content-Length/);
  assert.strictEqual(body, '');

  ({ head, body } = parts(await request('GET', '/chunked-stream')));
  assert.strictEqual(head.match(/Transfer-Encoding: chunked/g).length, 1);
  assert.strictEqual(body, '2\r\nab\r\n0\r\n\r\n');

  ({ head, body } = parts(await request('GET', '/informational')));
  assert.match(head, /^HTTP\/1\.1 102 Processing\r\n/);
  assert.doesNotMatch(head, /Transfer-Encoding|Content-Length/);
  assert.strictEqual(body, '');
  await stop(server);
});

test('upgrade requests are answered like any other and end the connection', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    assert.strictEqual(req.headers.upgrade, 'example');
    res.end('ok');
  }));
  const text = await raw(port, 'GET / HTTP/1.1\r\nHost: x\r\n' +
                               'Connection: Upgrade\r\nUpgrade: example\r\n\r\n');
  assert.match(text, /^HTTP\/1\.1 200 OK\r\n/);
  assert.match(text, /\r\nConnection: close\r\n/);
  assert.match(text, /\r\n\r\nok$/);
  await stop(server);
});

test('100 Continue is sent for HTTP/1.1 requests with a body', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end('ok');
  }, 3));
  // Without a body.
  let text = await raw(port, 'GET / HTTP/1.1\r\nHost: x\r\n' +
                             'Expect: 100-continue\r\nConnection: close\r\n\r\n');
  assert.match(text, /^HTTP\/1\.1 200 OK\r\n/);
  // HTTP/1.0 has no interim responses.
  text = await raw(port, 'POST / HTTP/1.0\r\nExpect: 100-continue\r\n' +
                         'Content-Length: 2\r\n\r\nhi');
  assert.match(text, /^HTTP\/1\.1 200 OK\r\n/);
  // The name of the header in any case.
  text = await raw(port, 'POST / HTTP/1.1\r\nHost: x\r\neXPECT: 100-continue\r\n' +
                         'Content-Length: 2\r\nConnection: close\r\n\r\nhi');
  assert.match(text, /^HTTP\/1\.1 100 Continue\r\n\r\nHTTP\/1\.1 200 OK\r\n/);
  await stop(server);
});

test('a parse error after a pipelined request aborts it', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    req.on('aborted', common.mustCall(() => {
      // The connection is no longer in a state to answer on.
      res.end('too late');
    }));
  }));
  const text = await raw(port, `${get}not a request\r\n\r\n`);
  assert.strictEqual(text, 'HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n');
  await stop(server);
});

test('a parse error after the response started only ends the connection', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    req.on('aborted', common.mustCall());
    res.writeHead(200);
    res.write('partial');
  }));
  const text = await raw(port, (socket) => {
    socket.write('POST / HTTP/1.1\r\nHost: x\r\n' +
                 'Transfer-Encoding: chunked\r\n\r\n2\r\nhi\r\n');
    // Not a chunk size.
    socket.once('data', () => socket.write('zz\r\n'));
  });
  assert.match(text, /^HTTP\/1\.1 200 OK\r\n/);
  assert.match(text, /\r\n\r\n7\r\npartial\r\n$/);
  await stop(server);
});

test('a request cut short after its response is not reported', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    req.on('aborted', common.mustNotCall());
    res.end('early');
  }, 2));
  const text = await raw(port, (socket) => {
    socket.write('POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\nhello');
    socket.once('data', () => socket.destroy());
  });
  assert.match(text, /\r\n\r\nearly$/);
  assert.strictEqual(await fetch(`http://127.0.0.1:${port}/`).then((r) => r.text()),
                     'early');
  await stop(server);
});

test('large writes in separate turns are sent in order', async () => {
  const kLarge = 16 * 1024 * 1024;
  const { server, port } = await start(common.mustCall((req, res) => {
    res.write(Buffer.alloc(kLarge, 'a'));
    setImmediate(common.mustCall(() => {
      res.write(Buffer.alloc(kLarge, 'b'));
      res.end();
    }));
  }));
  const socket = net.connect(port, '127.0.0.1');
  socket.write(getAndClose);
  let length = 0;
  let tail;
  socket.on('data', (chunk) => {
    length += chunk.length;
    tail = chunk;
  });
  await new Promise((resolve) => socket.on('close', resolve));
  assert.ok(length > 2 * kLarge);
  assert.strictEqual(tail.toString('latin1').slice(-8), 'b\r\n0\r\n\r\n');
  await stop(server);
});

test('a reset while the last response of a connection is written', async () => {
  let pending;
  const { server, port } = await start(common.mustCall((req, res) => {
    if (req.url === '/settled') return res.end();
    res.setHeader('Connection', 'close');
    res.end(Buffer.alloc(16 * 1024 * 1024));
    pending = true;
  }, 3));
  const settled = () => raw(port, 'GET /settled HTTP/1.1\r\nHost: x\r\n' +
                                  'Connection: close\r\n\r\n');
  const socket = net.connect(port, '127.0.0.1');
  socket.pause();
  socket.on('error', () => {});
  socket.write(get);
  await settled();
  assert.strictEqual(pending, true);
  socket.resetAndDestroy();
  await new Promise((resolve) => socket.on('close', resolve));
  // The server noticed once it serves other connections again.
  await settled();
  await new Promise((resolve) => server.close(resolve));
});

test('a connection that goes away behind a pipelined response', async () => {
  for (const leave of ['destroy', 'end']) {
    const answered = Promise.withResolvers();
    const aborted = Promise.withResolvers();
    const { server, port } = await start(common.mustCall((req, res) => {
      // The first request is never answered, and the response to the second
      // one waits for it.
      if (req.url === '/1') return req.on('aborted', aborted.resolve);
      req.on('aborted', common.mustNotCall());
      res.end('two');
      answered.resolve();
    }, 2));
    const text = await raw(port, common.mustCall(async (socket) => {
      socket.write('GET /1 HTTP/1.1\r\nHost: x\r\n\r\n' +
                   'GET /2 HTTP/1.1\r\nHost: x\r\n\r\n');
      await answered.promise;
      socket[leave]();
    }));
    assert.strictEqual(text, '');
    await aborted.promise;
    await stop(server);
  }
});

test('timeouts leave connections that are written to alone', async () => {
  const kLarge = 16 * 1024 * 1024;
  const { server, port } = await start(common.mustCall((req, res) => {
    if (req.url === '/settled') return res.end();
    if (req.url === '/close') res.setHeader('Connection', 'close');
    res.end(Buffer.alloc(kLarge));
  }, 3));
  const slow = ['/', '/close'].map((path) => {
    const socket = net.connect(port, '127.0.0.1');
    socket.pause();
    socket.write(`GET ${path} HTTP/1.1\r\nHost: x\r\n\r\n`);
    return socket;
  });
  const late = raw(port, (socket) => socket.write('GET / HTTP/1.1\r\n'));
  await raw(port, 'GET /settled HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n');

  // Keep-alive and headers timeouts of 1 ms: the request that is late
  // tells that the connections were checked.
  server[kHandle].setTimeouts(1, 1, 0, 0, 1, 0, 0);
  assert.match(await late, /^HTTP\/1\.1 408 Request Timeout\r\n/);
  for (const socket of slow) {
    let length = 0;
    socket.on('data', (chunk) => { length += chunk.length; });
    socket.resume();
    // The connection that is kept alive is closed for being idle.
    await new Promise((resolve) => socket.on('close', resolve));
    assert.ok(length > kLarge);
  }
  await stop(server);
});

test('servers appear in heap snapshots', async () => {
  const { internalBinding } = require('internal/test/binding');
  const { buildEmbedderGraph } = internalBinding('heap_utils');
  const { server } = await start(common.mustNotCall());
  const node = buildEmbedderGraph()
    .find((node) => node.name === 'Node / BatchServer');
  assert.ok(node, 'no BatchServer node in the embedder graph');
  const fields = node.edges.map(({ name }) => name);
  for (const name of ['slab', 'heads', 'bodies']) {
    assert.ok(fields.includes(name), `no ${name} field in ${fields}`);
  }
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
