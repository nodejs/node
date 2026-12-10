'use strict';
const common = require('../common');
const assert = require('assert');
const http = require('http');
const net = require('net');

// Request parsing of batched servers: header and chunk syntax, lenient
// parsing, HTTP/1.0, pipelining, upgrades and requests cut short.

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

function bodies(text) {
  return text.split('HTTP/1.1 ').slice(1)
    .map((response) => response.slice(response.indexOf('\r\n\r\n') + 4));
}

function echo(req, res) {
  let body = '';
  req.setEncoding('latin1');
  req.on('data', (chunk) => { body += chunk; });
  req.on('end', common.mustCall(() => res.end(body)));
}

const tests = [];
function test(name, fn) {
  tests.push({ name, fn });
}

test('header values lose the whitespace around them', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    assert.strictEqual(req.headers['x-padded'], 'value');
    assert.strictEqual(req.headers['x-tabbed'], 'a b');
    assert.deepStrictEqual(req.rawHeaders.slice(2, 6),
                           ['X-Padded', 'value', 'X-Tabbed', 'a b']);
    res.end('ok');
  }));
  const text = await raw(port,
                         'GET / HTTP/1.1\r\nHost: x\r\nX-Padded:   value  \r\n' +
                         'X-Tabbed: a b \t \r\nConnection: close\r\n\r\n');
  assert.deepStrictEqual(bodies(text), ['ok']);
  await stop(server);
});

test('only 100-continue is an expectation that can be met', async () => {
  const { server, port } = await start(common.mustNotCall());
  for (const value of ['100-continuX', '200-continue']) {
    const text = await raw(port,
                           `GET / HTTP/1.1\r\nHost: x\r\nExpect: ${value}\r\n` +
                           'Connection: close\r\n\r\n');
    assert.match(text, /^HTTP\/1\.1 417 Expectation Failed\r\n/);
  }
  await stop(server);
});

test('chunk extensions are skipped', async () => {
  const { server, port } = await start(common.mustCall(echo));
  const text = await raw(port,
                         'POST / HTTP/1.1\r\nHost: x\r\n' +
                         'Transfer-Encoding: chunked\r\nConnection: close\r\n' +
                         '\r\n5;name=value\r\nhello\r\n1;last\r\n!\r\n0\r\n\r\n');
  assert.deepStrictEqual(bodies(text), ['hello!']);
  await stop(server);
});

test('header names have a length limit of their own', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end(`${req.rawHeaders[2].length}`);
  }), { maxHeaderSize: 256 * 1024 });
  const request = (length) =>
    `GET / HTTP/1.1\r\nHost: x\r\n${'n'.repeat(length)}: 1\r\n` +
    'Connection: close\r\n\r\n';
  assert.deepStrictEqual(bodies(await raw(port, request(32767))), ['32767']);
  assert.match(await raw(port, request(32768)),
               /^HTTP\/1\.1 431 Request Header Fields Too Large\r\n/);
  await stop(server);
});

test('insecureHTTPParser accepts invalid header values', async () => {
  const request = 'GET / HTTP/1.1\r\nHost: x\r\nX-Value: a\x08b\r\n' +
                  'Connection: close\r\n\r\n';
  {
    const { server, port } = await start(common.mustNotCall());
    assert.match(await raw(port, request), /^HTTP\/1\.1 400 Bad Request\r\n/);
    await stop(server);
  }
  for (const options of [
    { insecureHTTPParser: true },
    { httpValidation: 'insecure' },
    { httpValidation: 'relaxed' },
  ]) {
    const { server, port } = await start(common.mustCall((req, res) => {
      res.end(JSON.stringify(req.headers['x-value']));
    }), options);
    assert.deepStrictEqual(bodies(await raw(port, request)), ['"a\\bb"']);
    await stop(server);
  }
});

test('insecureHTTPParser accepts ambiguous framing', async () => {
  const request = 'POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n' +
                  'Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n' +
                  '5\r\nhello\r\n0\r\n\r\n';
  {
    const { server, port } = await start(common.mustNotCall());
    assert.match(await raw(port, request), /^HTTP\/1\.1 400 Bad Request\r\n/);
    await stop(server);
  }
  {
    // Only header values are relaxed.
    const { server, port } = await start(common.mustNotCall(),
                                         { httpValidation: 'relaxed' });
    assert.match(await raw(port, request), /^HTTP\/1\.1 400 Bad Request\r\n/);
    await stop(server);
  }
  const { server, port } = await start(common.mustCall(echo),
                                       { insecureHTTPParser: true });
  assert.deepStrictEqual(bodies(await raw(port, request)), ['hello']);
  await stop(server);
});

test('HTTP/1.0 responses of unknown length end with the connection', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    assert.strictEqual(req.httpVersion, '1.0');
    res.write('a');
    res.end('b');
  }, 2));
  for (const headers of ['', 'Connection: keep-alive\r\n']) {
    const text = await raw(port, `GET / HTTP/1.0\r\n${headers}\r\n`);
    assert.match(text, /^HTTP\/1\.1 200 OK\r\n/);
    assert.doesNotMatch(text, /transfer-encoding/i);
    assert.match(text, /\r\nConnection: close\r\n/);
    assert.match(text, /\r\n\r\nab$/);
  }
  await stop(server);
});

test('more pipelined requests than are parsed ahead', async () => {
  const count = 100;
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end(req.url);
  }, 3 * count));
  const expected = Array.from({ length: count }, (_, i) => `/${i}`);
  let request = '';
  for (let i = 0; i < count; i++) {
    request += `GET /${i} HTTP/1.1\r\nHost: x\r\n\r\n`;
  }
  // The server ends the connection after the last response, ...
  const closing = request.replace(/\r\n\r\n$/, '\r\nConnection: close\r\n\r\n');
  assert.deepStrictEqual(bodies(await raw(port, closing)), expected);
  // ... or the client ends its side with the last request, ...
  assert.deepStrictEqual(
    bodies(await raw(port, (socket) => socket.end(request))), expected);
  // ... or once it has every response.
  assert.deepStrictEqual(await new Promise((resolve) => {
    const socket = net.connect(port, '127.0.0.1');
    let received = '';
    socket.setEncoding('latin1');
    socket.on('data', (chunk) => {
      received += chunk;
      if (bodies(received).at(-1) === expected.at(-1)) socket.end();
    });
    socket.on('close', () => resolve(bodies(received)));
    socket.write(request);
  }), expected);
  await stop(server);
});

test('pipelined requests answered later are parsed later', async () => {
  const count = 100;
  const { server, port } = await start(common.mustCall((req, res) => {
    setImmediate(() => res.end(req.url));
  }, count));
  let request = '';
  for (let i = 0; i < count; i++) {
    request += `GET /${i} HTTP/1.1\r\nHost: x\r\n` +
               `${i === count - 1 ? 'Connection: close\r\n' : ''}\r\n`;
  }
  assert.deepStrictEqual(bodies(await raw(port, request)),
                         Array.from({ length: count }, (_, i) => `/${i}`));
  await stop(server);
});

test('a response before a pipelined upgrade is sent first', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end('first');
  }));
  server.on('upgrade', common.mustCall((req, socket, head) => {
    assert.strictEqual(req.url, '/upgrade');
    assert.strictEqual(head.length, 0);
    socket.end('HTTP/1.1 101 Switching Protocols\r\nUpgrade: echo\r\n' +
               'Connection: Upgrade\r\n\r\nraw');
  }));
  const text = await raw(port,
                         'GET / HTTP/1.1\r\nHost: x\r\n\r\n' +
                         'GET /upgrade HTTP/1.1\r\nHost: x\r\n' +
                         'Upgrade: echo\r\nConnection: Upgrade\r\n\r\n');
  const [first, second] = text.split('HTTP/1.1 ').slice(1);
  assert.match(first, /^200 OK\r\n/);
  assert.match(first, /\r\n\r\nfirst$/);
  assert.match(second, /^101 Switching Protocols\r\n/);
  assert.match(second, /\r\n\r\nraw$/);
  await stop(server);
});

test('the body of an upgrade request may follow the upgrade', async () => {
  const { server, port } = await start(common.mustNotCall());
  let client;
  server.on('upgrade', common.mustCall((req, stream) => {
    let body = '';
    req.setEncoding('latin1');
    req.on('data', (chunk) => { body += chunk; });
    req.on('end', common.mustCall(() => {
      assert.strictEqual(body, 'hello');
      stream.write('HTTP/1.1 101 Switching Protocols\r\nUpgrade: echo\r\n' +
                   'Connection: Upgrade\r\n\r\n');
    }));
    stream.setEncoding('latin1');
    stream.on('data', common.mustCall((chunk) => {
      assert.strictEqual(chunk, 'raw bytes');
      stream.end('RAW BYTES');
    }));
    // The rest of the request arrives once the upgrade is under way.
    client.write('hello');
  }));
  const text = await raw(port, common.mustCall((socket) => {
    client = socket;
    socket.write('POST / HTTP/1.1\r\nHost: x\r\nUpgrade: echo\r\n' +
                 'Connection: Upgrade\r\nContent-Length: 5\r\n\r\n');
    socket.once('data', common.mustCall(() => socket.write('raw bytes')));
  }));
  assert.match(text, /^HTTP\/1\.1 101 Switching Protocols\r\n/);
  assert.match(text, /\r\n\r\nRAW BYTES$/);
  await stop(server);
});

test('clientError listeners see every chunk after a parse error', async () => {
  const { server, port } = await start(common.mustNotCall());
  let client;
  const packets = [];
  server.on('clientError', common.mustCall((err, socket) => {
    assert.strictEqual(err.code, 'HPE_INVALID_METHOD');
    packets.push(err.rawPacket.toString('latin1'));
    // The socket stays open until the client ends its side.
    if (packets.length === 1) {
      client.write('more');
    } else {
      client.end();
    }
  }, 2));
  const text = await raw(port, (socket) => {
    client = socket;
    socket.write('FOO / HTTP/1.1\r\n\r\n');
  });
  assert.strictEqual(text, '');
  assert.deepStrictEqual(packets, ['FOO / HTTP/1.1\r\n\r\n', 'more']);
  await stop(server);
});

test('requests cut short are client errors', async () => {
  const { server, port } = await start(common.mustNotCall());
  // The default reply.
  assert.match(
    await raw(port, (socket) => socket.end('GET / HTTP/1.1\r\nHost: x')),
    /^HTTP\/1\.1 400 Bad Request\r\n/);

  server.on('clientError', common.mustCall((err, socket) => {
    assert.strictEqual(err.code, 'HPE_INVALID_EOF_STATE');
    socket.end('HTTP/1.1 418 Cut Short\r\n\r\n');
  }));
  assert.match(
    await raw(port, (socket) => socket.end('GET / HTTP/1.1\r\nHost: x')),
    /^HTTP\/1\.1 418 Cut Short\r\n/);
  await stop(server);
});

test('keepAlive turns TCP keep-alive on', async () => {
  const { server, port } = await start(common.mustCall((req, res) => {
    res.end('ok');
  }), { keepAlive: true, keepAliveInitialDelay: 1000 });
  assert.strictEqual(server.keepAlive, true);
  assert.strictEqual(server.keepAliveInitialDelay, 1000);
  const text = await raw(port,
                         'GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n');
  assert.deepStrictEqual(bodies(text), ['ok']);
  await stop(server);
});

if (common.hasIPv6) {
  test('dropped IPv6 connections are reported with their addresses', async () => {
    const server = http.createServer({ batched: true }, common.mustNotCall());
    server.maxConnections = 0;
    await new Promise((resolve) => server.listen(0, '::1', resolve));
    const { port } = server.address();
    const dropped = new Promise((resolve) => server.once('drop', resolve));
    const socket = net.connect(port, '::1');
    socket.on('error', () => {});
    const data = await dropped;
    assert.strictEqual(data.localAddress, '::1');
    assert.strictEqual(data.localPort, port);
    assert.strictEqual(data.localFamily, 'IPv6');
    assert.strictEqual(data.remoteAddress, '::1');
    assert.strictEqual(data.remoteFamily, 'IPv6');
    socket.destroy();
    await stop(server);
  });
}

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
