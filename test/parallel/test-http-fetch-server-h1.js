// Flags: --experimental-http-serve --no-warnings
'use strict';

// HTTP/1.x connection handling of the Fetch Server API, exercised with raw
// sockets.

const common = require('../common');
if (!common.hasHttpServe) common.skip('missing Fetch Server API');

const assert = require('assert');
const net = require('net');
const { once } = require('events');
const { test } = require('node:test');
const { serve, ServerResponse } = require('http').fetchServer;

const handler = {
  async fetch(ctx) {
    const { request } = ctx;
    const url = new URL(request.url);
    switch (url.pathname) {
      case '/delay':
        await new Promise((resolve) =>
          setTimeout(resolve, Number(url.searchParams.get('ms'))));
        return new ServerResponse(url.searchParams.get('id'));
      case '/stream': {
        async function* body() {
          yield [Buffer.from('a')];
          await new Promise(setImmediate);
          yield [Buffer.from('bc')];
        }
        return new ServerResponse(body());
      }
      case '/no-content':
        return new ServerResponse(null, { status: 204 });
      case '/not-modified':
        return new ServerResponse(null, { status: 304 });
      case '/ignore-body':
        return new ServerResponse('ignored');
      case '/echo': {
        const chunks = [];
        for await (const batch of request) chunks.push(...batch);
        const trailers = await request.trailers;
        return new ServerResponse(Buffer.concat(chunks), {
          headers: { 'x-trailer': trailers.get('x-t') ?? '' },
        });
      }
      case '/length-mismatch': {
        async function* body() {
          yield [Buffer.from('abcd')];
        }
        return new ServerResponse(body(), {
          headers: { 'content-length': '10' },
        });
      }
      case '/url':
        return new ServerResponse(request.url);
      case '/method':
        return new ServerResponse(request.method);
      default:
        return new ServerResponse('ok');
    }
  },
};

async function start(options = {}) {
  const server = serve(handler, { port: 0, hostname: '127.0.0.1', ...options });
  await server.ready;
  return { server, port: [...server][0].address.port };
}

// Parses consecutive HTTP/1.x responses from data, as far as complete.
function parseResponses(data, { head = false } = {}) {
  const responses = [];
  let offset = 0;
  for (;;) {
    const end = data.indexOf('\r\n\r\n', offset);
    if (end === -1) break;
    const lines = data.slice(offset, end).split('\r\n');
    const [, version, status] = /^HTTP\/(\d\.\d) (\d{3})/.exec(lines[0]);
    const headers = {};
    for (const line of lines.slice(1)) {
      const colon = line.indexOf(':');
      headers[line.slice(0, colon).toLowerCase()] = line.slice(colon + 1).trim();
    }
    let position = end + 4;
    let body = '';
    const noBody = head || status === '204' || status === '304' ||
      status[0] === '1';
    if (!noBody && headers['transfer-encoding'] === 'chunked') {
      let complete = false;
      for (;;) {
        const lineEnd = data.indexOf('\r\n', position);
        if (lineEnd === -1) break;
        const size = parseInt(data.slice(position, lineEnd), 16);
        if (size === 0) {
          const trailerEnd = data.indexOf('\r\n\r\n', lineEnd);
          if (trailerEnd === -1 && data.slice(lineEnd, lineEnd + 4) !== '\r\n\r\n') break;
          position = data.indexOf('\r\n\r\n', lineEnd - 2) + 4;
          complete = true;
          break;
        }
        if (data.length < lineEnd + 2 + size + 2) break;
        body += data.slice(lineEnd + 2, lineEnd + 2 + size);
        position = lineEnd + 2 + size + 2;
      }
      if (!complete) break;
    } else if (!noBody && headers['content-length'] !== undefined) {
      const length = Number(headers['content-length']);
      if (data.length < position + length) break;
      body = data.slice(position, position + length);
      position += length;
    } else if (!noBody) {
      // Delimited by the end of the connection.
      body = data.slice(position);
      position = data.length;
    }
    responses.push({ version, status: Number(status), headers, body });
    offset = position;
  }
  return responses;
}

// Sends raw data and collects the response bytes until the connection ends
// or until count responses have been received.
function exchange(port, data, { count = Infinity, end = false } = {}) {
  return new Promise((resolve, reject) => {
    const socket = net.connect(port, '127.0.0.1');
    let received = '';
    let closed = false;
    socket.setEncoding('latin1');
    socket.on('data', (chunk) => {
      received += chunk;
      if (parseResponses(received).length >= count) {
        socket.destroy();
        resolve({ received, closed });
      }
    });
    socket.on('end', () => { closed = true; });
    socket.on('close', () => resolve({ received, closed: true }));
    socket.on('error', reject);
    socket.write(data);
    if (end) socket.end();
  });
}

test('pipelined responses are sent in request order', async () => {
  const { server, port } = await start();
  try {
    const { received } = await exchange(port,
                                        'GET /delay?ms=60&id=1 HTTP/1.1\r\nHost: x\r\n\r\n' +
      'GET /delay?ms=0&id=2 HTTP/1.1\r\nHost: x\r\n\r\n' +
      'GET /delay?ms=30&id=3 HTTP/1.1\r\nHost: x\r\n\r\n', { count: 3 });
    const responses = parseResponses(received);
    assert.deepStrictEqual(responses.map((r) => r.body), ['1', '2', '3']);
  } finally {
    await server.close();
  }
});

test('persistent connections and Connection: close', async () => {
  const { server, port } = await start();
  try {
    const keepAlive = await exchange(port,
                                     'GET / HTTP/1.1\r\nHost: x\r\n\r\n', { count: 1 });
    const [first] = parseResponses(keepAlive.received);
    assert.strictEqual(first.status, 200);
    assert.strictEqual(first.headers.connection, 'keep-alive');
    assert.match(first.headers['keep-alive'], /^timeout=\d+$/);
    assert.ok(first.headers.date);

    const close = await exchange(port,
                                 'GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n');
    assert.strictEqual(close.closed, true);
    const [closed] = parseResponses(close.received);
    assert.strictEqual(closed.headers.connection, 'close');
    assert.strictEqual(closed.body, 'ok');
  } finally {
    await server.close();
  }
});

test('HTTP/1.0', async () => {
  const { server, port } = await start();
  try {
    const plain = await exchange(port, 'GET / HTTP/1.0\r\n\r\n');
    assert.strictEqual(plain.closed, true);
    const [response] = parseResponses(plain.received);
    assert.strictEqual(response.version, '1.1');
    assert.strictEqual(response.body, 'ok');
    assert.notStrictEqual(response.headers.connection, 'keep-alive');

    const keepAlive = await exchange(port,
                                     'GET / HTTP/1.0\r\nConnection: keep-alive\r\n\r\n',
                                     { count: 1 });
    assert.strictEqual(parseResponses(keepAlive.received)[0].headers.connection,
                       'keep-alive');

    // A body of unknown length is delimited by closing the connection.
    const streamed = await exchange(port, 'GET /stream HTTP/1.0\r\n\r\n');
    const [body] = parseResponses(streamed.received);
    assert.strictEqual(body.headers['transfer-encoding'], undefined);
    assert.strictEqual(body.body, 'abc');
  } finally {
    await server.close();
  }
});

test('response framing', async () => {
  const { server, port } = await start();
  try {
    const { received } = await exchange(port,
                                        'GET /stream HTTP/1.1\r\nHost: x\r\n\r\n' +
      'GET /no-content HTTP/1.1\r\nHost: x\r\n\r\n' +
      'GET /not-modified HTTP/1.1\r\nHost: x\r\n\r\n' +
      'GET / HTTP/1.1\r\nHost: x\r\n\r\n', { count: 4 });
    const [stream, noContent, notModified, plain] = parseResponses(received);
    assert.strictEqual(stream.headers['transfer-encoding'], 'chunked');
    assert.strictEqual(stream.body, 'abc');
    assert.strictEqual(noContent.status, 204);
    assert.strictEqual(noContent.headers['content-length'], undefined);
    assert.strictEqual(notModified.status, 304);
    assert.strictEqual(plain.headers['content-length'], '2');
    assert.strictEqual(plain.body, 'ok');
  } finally {
    await server.close();
  }
});

test('request framing and targets', async () => {
  const { server, port } = await start();
  try {
    const { received } = await exchange(port,
                                        'POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n' +
      'Trailer: x-t\r\n\r\n3\r\nabc\r\n2\r\nde\r\n0\r\nx-t: yes\r\n\r\n' +
      'POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\n\r\nxyz' +
      'GET http://example.com/url?q HTTP/1.1\r\nHost: x\r\n\r\n' +
      'OPTIONS * HTTP/1.1\r\nHost: x\r\n\r\n', { count: 4 });
    const [chunked, sized, absolute, asterisk] = parseResponses(received);
    assert.strictEqual(chunked.body, 'abcde');
    assert.strictEqual(chunked.headers['x-trailer'], 'yes');
    assert.strictEqual(sized.body, 'xyz');
    assert.strictEqual(absolute.body, 'http://example.com/url?q');
    assert.strictEqual(asterisk.status, 204);
    assert.match(asterisk.headers.allow, /GET/);
  } finally {
    await server.close();
  }
});

test('an unread request body does not break the connection', async () => {
  const { server, port } = await start();
  try {
    const { received } = await exchange(port,
                                        'POST /ignore-body HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello' +
      'GET / HTTP/1.1\r\nHost: x\r\n\r\n', { count: 2 });
    const [ignored, next] = parseResponses(received);
    assert.strictEqual(ignored.body, 'ignored');
    assert.strictEqual(next.body, 'ok');
  } finally {
    await server.close();
  }
});

test('invalid requests', async () => {
  const { server, port } = await start();
  try {
    const noHost = await exchange(port, 'GET / HTTP/1.1\r\n\r\n');
    assert.strictEqual(parseResponses(noHost.received)[0].status, 400);
    assert.strictEqual(noHost.closed, true);

    const malformed = await exchange(port, 'GET / HTTP/1.1\r\nBad Header\r\n\r\n');
    assert.strictEqual(parseResponses(malformed.received)[0].status, 400);
    assert.strictEqual(malformed.closed, true);

    const expectation = await exchange(port,
                                       'GET / HTTP/1.1\r\nHost: x\r\nExpect: something\r\n\r\n',
                                       { count: 1 });
    assert.strictEqual(parseResponses(expectation.received)[0].status, 417);
  } finally {
    await server.close();
  }
});

test('header size limit', async () => {
  const { server, port } = await start({ limits: { maxHeaderSize: 1024 } });
  try {
    const large = await exchange(port,
                                 `GET / HTTP/1.1\r\nHost: x\r\nX-Large: ${'a'.repeat(2048)}\r\n\r\n`);
    const [response] = parseResponses(large.received);
    assert.ok(response.status === 400 || response.status === 431, response.status);
    assert.strictEqual(large.closed, true);
  } finally {
    await server.close();
  }
});

test('a response longer or shorter than its Content-Length resets', async () => {
  const { server, port } = await start();
  try {
    const { received, closed } = await exchange(port,
                                                'GET /length-mismatch HTTP/1.1\r\nHost: x\r\n\r\n');
    assert.strictEqual(closed, true);
    // The connection ends before the declared length.
    assert.deepStrictEqual(parseResponses(received), []);
  } finally {
    await server.close();
  }
});

test('maxRequestsPerConnection', async () => {
  const { server, port } = await start({
    limits: { maxRequestsPerConnection: 2 },
  });
  try {
    const { received, closed } = await exchange(port,
                                                'GET / HTTP/1.1\r\nHost: x\r\n\r\n' +
      'GET / HTTP/1.1\r\nHost: x\r\n\r\n');
    const responses = parseResponses(received);
    assert.strictEqual(responses.length, 2);
    assert.strictEqual(responses[1].headers.connection, 'close');
    assert.strictEqual(closed, true);
  } finally {
    await server.close();
  }
});

test('idle timeout closes persistent connections', async () => {
  const { server, port } = await start({ timeouts: { idle: 50 } });
  try {
    const socket = net.connect(port, '127.0.0.1');
    socket.write('GET / HTTP/1.1\r\nHost: x\r\n\r\n');
    socket.resume();
    const started = Date.now();
    await once(socket, 'close');
    assert.ok(Date.now() - started < 5000);
  } finally {
    await server.close();
  }
});

test('close() ends idle connections and lets requests in progress finish', async () => {
  const { server, port } = await start();
  const idle = net.connect(port, '127.0.0.1');
  idle.write('GET / HTTP/1.1\r\nHost: x\r\n\r\n');
  idle.setEncoding('latin1');
  let idleData = '';
  idle.on('data', (chunk) => idleData += chunk);
  await new Promise((resolve) => idle.once('data', resolve));

  const busy = net.connect(port, '127.0.0.1');
  busy.setEncoding('latin1');
  let busyData = '';
  busy.on('data', (chunk) => busyData += chunk);
  busy.write('GET /delay?ms=100&id=late HTTP/1.1\r\nHost: x\r\n\r\n');
  await new Promise((resolve) => setTimeout(resolve, 20));

  const closed = server.close();
  await Promise.all([once(idle, 'close'), once(busy, 'close'), closed]);
  assert.strictEqual(parseResponses(idleData).length, 1);
  const [late] = parseResponses(busyData);
  assert.strictEqual(late.body, 'late');
  assert.strictEqual(late.headers.connection, 'close');
});

test('methods are passed through', async () => {
  const { server, port } = await start();
  try {
    const { received } = await exchange(port,
                                        'PATCH /method HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\n\r\n',
                                        { count: 1 });
    assert.strictEqual(parseResponses(received)[0].body, 'PATCH');
  } finally {
    await server.close();
  }
});

test('a large request body is received in full', async () => {
  const { server, port } = await start();
  try {
    const body = Buffer.alloc(1024 * 1024, 'x');
    const { received } = await exchange(port, Buffer.concat([
      Buffer.from(`POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: ${body.length}\r\n\r\n`),
      body,
      Buffer.from('GET / HTTP/1.1\r\nHost: x\r\n\r\n'),
    ]), { count: 2 });
    const [echo, next] = parseResponses(received);
    assert.strictEqual(echo.body.length, body.length);
    assert.strictEqual(next.body, 'ok');
  } finally {
    await server.close();
  }
});

test('a declined upgrade is answered as a request', async () => {
  const { server, port } = await start();
  try {
    const { received } = await exchange(port,
                                        'GET /method HTTP/1.1\r\nHost: x\r\nConnection: upgrade\r\n' +
      'Upgrade: something\r\n\r\nGET / HTTP/1.1\r\nHost: x\r\n\r\n', { count: 2 });
    const [declined, next] = parseResponses(received);
    assert.strictEqual(declined.body, 'GET');
    assert.strictEqual(next.body, 'ok');
  } finally {
    await server.close();
  }
});

test('headers timeout', async () => {
  const { server, port } = await start({ timeouts: { headers: 200 } });
  try {
    const { received, closed } = await exchange(port, 'GET / HTTP/1.1\r\nHost:');
    assert.strictEqual(closed, true);
    assert.strictEqual(parseResponses(received)[0].status, 408);
  } finally {
    await server.close();
  }
});

test('close() waits for a request that is arriving, and refuses it', async () => {
  const { server, port } = await start();
  // A connection that has sent nothing is idle.
  const silent = net.connect(port, '127.0.0.1');
  await once(silent, 'connect');

  const partial = net.connect(port, '127.0.0.1');
  partial.setEncoding('latin1');
  let data = '';
  partial.on('data', (chunk) => data += chunk);
  partial.write('GET / HTTP/1.1\r\nHost:');
  await new Promise((resolve) => setTimeout(resolve, 20));

  const closed = server.close();
  await once(silent, 'close');
  assert.strictEqual(partial.destroyed, false);
  partial.write(' x\r\n\r\n');
  await Promise.all([once(partial, 'close'), closed]);
  const [refused] = parseResponses(data);
  assert.strictEqual(refused.status, 503);
  assert.strictEqual(refused.headers.connection, 'close');
});
