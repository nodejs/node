'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');
const assert = require('assert');
const http2 = require('http2');
const net = require('net');

// When a session closes gracefully while a request still has unread data, the
// stream stays readable but the session no longer has a socket. Accessing
// req.socket must not throw in that state.

const body = Buffer.alloc(60 * 1024, 'a');
let request;
let received = 0;
let closed = false;

const server = http2.createServer(common.mustCall((req, res) => {
  request = req;
  // Pause immediately so that part of the body stays buffered.
  req.pause();
  assert.ok(req.socket instanceof net.Socket);
  assert.strictEqual(typeof req.socket.remoteAddress, 'string');
  res.end('ok');

  req.on('data', common.mustCallAtLeast((chunk) => {
    if (closed) {
      assert.strictEqual(req.socket.remoteAddress, undefined);
    }
    received += chunk.length;
  }, 2));
  req.on('end', common.mustCall(() => {
    assert.strictEqual(received, body.length);
    server.close();
  }));
}));

server.on('session', common.mustCall((session) => {
  session.on('close', common.mustCall(() => {
    closed = true;
    const { stream, socket } = request;
    assert.strictEqual(stream.destroyed, false);
    assert.strictEqual(stream.session, session);
    assert.strictEqual(session.socket, undefined);

    assert.strictEqual(socket.remoteAddress, undefined);
    assert.strictEqual('remoteAddress' in socket, false);
    assert.strictEqual(Object.getPrototypeOf(socket),
                       Object.getPrototypeOf(stream));
    socket.custom = true;
    assert.strictEqual(socket.custom, true);

    for (const method of ['write', 'read', 'pause', 'resume']) {
      assert.throws(() => socket[method](), {
        code: 'ERR_HTTP2_NO_SOCKET_MANIPULATION',
      });
    }

    request.resume();
  }));
}));

server.listen(0, common.mustCall(() => {
  const client = http2.connect(`http://localhost:${server.address().port}`);
  const req = client.request({ ':method': 'POST' });
  req.on('close', common.mustCall(() => client.close()));
  req.resume();
  req.end(body);
}));
