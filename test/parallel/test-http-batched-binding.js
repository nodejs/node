// Flags: --expose-internals
'use strict';
const common = require('../common');
const assert = require('assert');
const net = require('net');
const { internalBinding } = require('internal/test/binding');
const { BatchServer } = internalBinding('http_batch');
const {
  UV_EBADF, UV_EBUSY, UV_EINVAL, UV_ENOTSUP,
} = internalBinding('uv');

// The http_batch binding on its own: calls and response records that the
// servers built on it do not produce.

const kOpComplete = 4;
const kOpRaw = 6;
const kOpShutdown = 7;
const kOpConnectionRaw = 8;
const kOpExternalBody = 0x80;
const kUserConnectionClose = 1 << 4;
const kConnectionOpen = 0xFFFFFFFA;
const kDrop = 0xFFFFFFF3;
const kAnnounceConnections = 1 << 3;

const get = 'GET / HTTP/1.1\r\nHost: x\r\n\r\n';

// A binding. `onRequest(id, connectionId)` runs for the first request of
// every batch, and `onRecords(bodies)` for batches without requests.
function create(onRequest, { maxConnections = -1, flags = 0, onRecords } = {}) {
  const shared = Buffer.alloc(64 * 1024);
  const server = {};
  server.closed = new Promise((resolve) => {
    server.handle = new BatchServer((headsLength, heads, bodies) => {
      if (headsLength > 0) {
        onRequest(shared.readUInt32LE(0), shared.readUInt32LE(16));
      } else {
        onRecords?.(bodies);
      }
    }, resolve, shared);
  });
  server.handle.configure(flags, 0, maxConnections, 0, 0);
  server.handle.setTimeouts(0, 0, 0, 0, 0, 0, 0);
  return server;
}

function listen(server) {
  assert.strictEqual(server.handle.listen('127.0.0.1', 0, 511, 0), 0);
  const address = {};
  assert.strictEqual(server.handle.getsockname(address), 0);
  return address.port;
}

// One response record, padded like the encoder of the servers does. `used`
// is its length without the padding.
function record(op, id, { flags = 0, status = 200, head = '', body = '',
                          bodyLength = Buffer.byteLength(body) } = {}) {
  const length = 16 + Buffer.byteLength(head) + Buffer.byteLength(body);
  const buffer = Buffer.alloc((length + 3) & ~3);
  buffer.used = length;
  buffer[0] = op;
  buffer[1] = flags;
  buffer.writeUInt16LE(status, 2);
  buffer.writeUInt32LE(id, 4);
  buffer.writeUInt32LE(Buffer.byteLength(head), 8);
  buffer.writeUInt32LE(bodyLength, 12);
  buffer.write(head + body, 16, 'latin1');
  return buffer;
}

function apply(handle, buffer, externals) {
  handle.writeResponses(buffer, buffer.length, externals);
}

function exchange(port, data = get) {
  return new Promise((resolve) => {
    const socket = net.connect(port, '127.0.0.1');
    let received = '';
    socket.setEncoding('latin1');
    socket.on('data', (chunk) => { received += chunk; });
    socket.on('close', () => resolve(received));
    if (data !== '') socket.write(data);
  });
}

const ok = {
  flags: kUserConnectionClose,
  head: 'HTTP/1.1 200 OK\r\n',
  body: 'ok',
};

const tests = [];
function test(name, options, fn = options) {
  if (options.skip !== true) tests.push({ name, fn });
}

test('calls that cannot be served return an error code', async () => {
  const server = create(common.mustNotCall());
  const { handle } = server;
  assert.strictEqual(handle.getsockname({}), UV_EBADF);
  assert.strictEqual(handle.listen('not an address', 0, 511, 0), UV_EINVAL);
  if (!common.isWindows) {
    assert.strictEqual(handle.listenFd(0x7ffffff0, 511, true), UV_EBADF);
    assert.strictEqual(handle.adopt(0x7ffffff0), UV_EINVAL);
  }
  // unref() before listen() applies to the listener.
  handle.unref();
  listen(server);
  handle.ref();
  handle.close();
  handle.close();
  await server.closed;
});

test('records that are incomplete or unknown are skipped', async () => {
  const head = 'HTTP/1.1 200 OK\r\n';
  const server = create(common.mustCall((id) => {
    const { handle } = server;
    // An unknown operation.
    apply(handle, record(99, id));
    // A record longer than what is passed.
    const cut = record(kOpComplete, id, { head, body: 'cut' });
    handle.writeResponses(cut, cut.length - 4);
    // An external body without the list of externals, and one that is
    // neither a string nor a view.
    const external = record(kOpComplete | kOpExternalBody, id,
                            { head, body: '\0\0\0\0', bodyLength: 4 });
    apply(handle, external);
    apply(handle, external, [42]);
    // Operations of connections that are gone.
    apply(handle, record(kOpShutdown, 0x7ffffff0));
    apply(handle, record(kOpConnectionRaw, 0x7ffffff0, { body: 'x' }));
    // Empty external bodies.
    const empty = record(kOpRaw | kOpExternalBody, id,
                         { body: '\0\0\0\0', bodyLength: 0 });
    apply(handle, empty, ['']);
    apply(handle, empty, [Buffer.alloc(0)]);
    // A record without its padding.
    const short = record(kOpRaw, id, { body: 'x' });
    assert.notStrictEqual(short.used % 4, 0);
    handle.writeResponses(short, short.used);
    const unpadded = record(kOpComplete, id, {
      flags: kUserConnectionClose,
      head,
      body: 'done!',
    });
    // Followed by a second response to the same request.
    const again = record(kOpComplete, id, { head, body: 'again' });
    handle.writeResponses(Buffer.concat([unpadded, again]),
                          unpadded.length + again.used);
  }));
  const port = listen(server);
  const text = await exchange(port);
  assert.match(text, /^xHTTP\/1\.1 200 OK\r\n/);
  assert.match(text, /\r\n\r\ndone!$/);
  server.handle.close();
  await server.closed;
});

test('operations on a connection that is shutting down are dropped', async () => {
  const server = create(common.mustCall((id, connection) => {
    const { handle } = server;
    apply(handle, record(kOpShutdown, connection));
    apply(handle, record(kOpShutdown, connection));
    apply(handle, record(kOpConnectionRaw, connection, { body: 'late' }));
    apply(handle, record(kOpComplete, id, ok));
  }));
  const port = listen(server);
  assert.strictEqual(await exchange(port), '');
  server.handle.close();
  await server.closed;
});

test('calls for connections that are gone are ignored', async () => {
  const server = create(common.mustCall((id, connection) => {
    const { handle } = server;
    const gone = 0x7ffffff0;
    assert.strictEqual(handle.detach(gone), UV_EBADF);
    assert.strictEqual(handle.upgrade(gone), UV_EBADF);
    assert.strictEqual(handle.connectionAddress(gone, true, {}), UV_EBADF);
    assert.strictEqual(handle.writeQueueSize(gone), 0);
    assert.strictEqual(handle.closeConnection(gone, false), undefined);
    assert.strictEqual(handle.pauseConnection(gone), undefined);
    assert.strictEqual(handle.resumeConnection(gone), undefined);
    assert.strictEqual(handle.setConnectionTimeout(gone, 10), undefined);
    assert.strictEqual(handle.setNoDelay(gone, true), undefined);
    assert.strictEqual(handle.setKeepAlive(gone, true, 1000), undefined);
    assert.strictEqual(handle.watchDrain(gone), undefined);
    assert.strictEqual(handle.sniDone(gone), undefined);
    assert.strictEqual(handle.peerCertificate(gone, false), undefined);
    assert.strictEqual(handle.peerVerifyError(gone), undefined);
    const info = {};
    assert.strictEqual(handle.tlsInfo(gone, info), undefined);

    // A connection without TLS has nothing to report either.
    assert.strictEqual(handle.sniDone(connection), undefined);
    assert.strictEqual(handle.peerCertificate(connection, false), undefined);
    assert.strictEqual(handle.peerVerifyError(connection), undefined);
    assert.strictEqual(handle.tlsInfo(connection, info), undefined);
    assert.deepStrictEqual(info, {});
    // Nor does it have a timeout to clear.
    handle.setConnectionTimeout(connection, 0);

    apply(handle, record(kOpComplete, id, ok));
  }));
  // Callbacks for TLS that are enabled before there is a context.
  server.handle.enableSni();
  server.handle.enableKeylog();
  const port = listen(server);
  assert.match(await exchange(port), /\r\n\r\nok$/);
  server.handle.close();
  await server.closed;
});

test('a connection with a response in flight cannot be detached', async () => {
  const kLarge = 16 * 1024 * 1024;
  const server = create(common.mustCall((id, connection) => {
    const { handle } = server;
    // Two pipelined requests. The response to the first one is too large to
    // be written at once.
    apply(handle, record(kOpComplete, id, {
      head: 'HTTP/1.1 200 OK\r\n',
      body: 'a'.repeat(kLarge),
    }));
    assert.strictEqual(handle.detach(connection), UV_EBUSY);
    apply(handle, record(kOpComplete, id + 1, ok));
  }));
  const port = listen(server);
  const text = await exchange(port, get + get);
  assert.ok(text.length > kLarge);
  assert.match(text.slice(-64), /\r\n\r\nok$/);
  server.handle.close();
  await server.closed;
});

test('connections of Unix sockets have no TCP options', {
  skip: common.isWindows,
}, async () => {
  const tmpdir = require('../common/tmpdir');
  tmpdir.refresh();
  const server = create(common.mustCall((id, connection) => {
    const { handle } = server;
    handle.setNoDelay(connection, true);
    handle.setKeepAlive(connection, true, 1000);
    assert.strictEqual(handle.connectionAddress(connection, true, {}),
                       UV_ENOTSUP);
    // A reset is an ordinary close.
    handle.closeConnection(connection, true);
  }));
  assert.strictEqual(server.handle.listenPipe(common.PIPE, 511, 0), 0);
  assert.strictEqual(server.handle.getsockname({}), common.PIPE);
  const text = await new Promise((resolve) => {
    const socket = net.connect(common.PIPE);
    let received = '';
    socket.on('data', (chunk) => { received += chunk; });
    socket.on('close', () => resolve(received));
    socket.write(get);
  });
  assert.strictEqual(text, '');
  server.handle.close();
  await server.closed;
});

test('adopted connections over the limit are dropped', {
  skip: common.isWindows,
}, async () => {
  const server = create(common.mustNotCall(), {
    maxConnections: 0,
    onRecords: common.mustCall((bodies) => {
      assert.strictEqual(bodies.readUInt32LE(0), 0);
      assert.strictEqual(bodies.readUInt32LE(4), kDrop);
    }),
  });
  const acceptor = net.createServer(common.mustCall((socket) => {
    assert.strictEqual(server.handle.adopt(socket._handle.fd), 0);
    socket.destroy();
  }));
  await new Promise((resolve) => acceptor.listen(0, '127.0.0.1', resolve));
  // The client sends nothing: closing a connection with unread data resets it.
  assert.strictEqual(await exchange(acceptor.address().port, ''), '');
  acceptor.close();
  server.handle.close();
  await server.closed;
});

test('connections adopted while closing are closed', {
  skip: common.isWindows,
}, async () => {
  let delivered;
  const request = new Promise((resolve) => { delivered = resolve; });
  const server = create(common.mustCall((id) => delivered(id)));
  const acceptor = net.createServer(common.mustCall((socket) => {
    assert.strictEqual(server.handle.adopt(socket._handle.fd), 0);
    socket.destroy();
  }));
  await new Promise((resolve) => acceptor.listen(0, '127.0.0.1', resolve));
  const first = exchange(listen(server));
  const id = await request;
  // The connection of the request keeps the binding open.
  server.handle.close();
  assert.strictEqual(await exchange(acceptor.address().port, ''), '');
  apply(server.handle, record(kOpComplete, id, ok));
  assert.match(await first, /\r\n\r\nok$/);
  acceptor.close();
  await server.closed;
});

// eslint-disable-next-line node-core/crypto-check
test('TLS connections', { skip: !common.hasCrypto }, async () => {
  const tls = require('tls');
  const fixtures = require('../common/fixtures');
  const context = tls.createSecureContext({
    key: fixtures.readKey('agent1-key.pem'),
    cert: fixtures.readKey('agent1-cert.pem'),
  });
  let opened;
  const server = create(common.mustCall((id, connection) => {
    // The TLS session cannot be handed over.
    assert.strictEqual(server.handle.detach(connection), UV_ENOTSUP);
    // No handshake waits for a context.
    assert.strictEqual(server.handle.sniDone(connection), undefined);
    apply(server.handle, record(kOpComplete, id, ok));
  }), {
    flags: kAnnounceConnections,
    onRecords: common.mustCallAtLeast((bodies) => {
      if (bodies?.readUInt32LE(4) === kConnectionOpen) {
        opened(bodies.readUInt32LE(0));
      }
    }),
  });
  const { handle } = server;
  handle.setSecureContext(context.context, false, false, undefined);
  handle.setRenegotiation(false, 3, 600);
  const port = listen(server);

  // Before the handshake there is no cipher to report.
  const connection = new Promise((resolve) => { opened = resolve; });
  const idle = net.connect(port, '127.0.0.1');
  const info = {};
  handle.tlsInfo(await connection, info);
  assert.strictEqual(info.cipher, undefined);
  assert.strictEqual(info.secureEstablished, false);
  idle.destroy();

  const request = (options, data = get) => new Promise((resolve, reject) => {
    const socket = tls.connect({
      port,
      host: '127.0.0.1',
      rejectUnauthorized: false,
      ...options,
    }, () => socket.write(data));
    let received = '';
    socket.setEncoding('latin1');
    socket.on('data', (chunk) => { received += chunk; });
    socket.on('error', reject);
    socket.on('close', () => resolve(received));
  });
  opened = () => {};
  assert.match(await request(), /\r\n\r\nok$/);

  // An ALPN choice that is not one of the protocols the client offered is
  // refused: an offset past the list, or one that is not the start of a
  // protocol.
  for (const offset of [1000, 1]) {
    handle.setAlpnCallback(common.mustCall(() => offset));
    await assert.rejects(request({ ALPNProtocols: ['http/1.1'] }), {
      code: 'ERR_SSL_TLSV1_ALERT_NO_APPLICATION_PROTOCOL',
    });
  }

  // So is every protocol when the callback throws.
  handle.setAlpnCallback(common.mustCall(() => { throw new Error('refused'); }));
  process.once('uncaughtException', common.mustCall((err) => {
    assert.strictEqual(err.message, 'refused');
  }));
  await assert.rejects(request({ ALPNProtocols: ['http/1.1'] }), {
    code: 'ERR_SSL_TLSV1_ALERT_NO_APPLICATION_PROTOCOL',
  });

  // Without a handshake timeout, a connection that is not secure yet has
  // no time limit: it is still there after one that takes too long to send
  // its request is gone.
  let open = true;
  const accepted = new Promise((resolve) => { opened = resolve; });
  const stalled = net.connect(port, '127.0.0.1');
  stalled.on('close', () => { open = false; });
  await accepted;
  opened = () => {};
  handle.setTimeouts(0, 1, 0, 1, 1, 0, 0);
  assert.match(await request({}, 'GET / HTTP/1.1\r\n'),
               /^HTTP\/1\.1 408 Request Timeout\r\n/);
  assert.strictEqual(open, true);
  stalled.destroy();
  handle.close();
  await server.closed;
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
