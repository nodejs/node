'use strict';

// A socket may be passed to http2 while data that was written to it before, for
// example the response to an HTTP/1 request, is still being sent. The session
// has to wait for that, and must not take those writes for its own.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const http2 = require('http2');
const net = require('net');
const tls = require('tls');
const fixtures = require('../common/fixtures');
const { kClientMagic } = require('../common/http2');

const chunk = Buffer.alloc(1024 * 1024, 'a');
const marker = Buffer.from('marker');

// A single write of any size may be flushed synchronously on some platforms,
// so keep writing until one is left pending.
function writeUntilPending(socket) {
  let writes = 0;
  do {
    writes++;
    socket.write(chunk);
  } while (socket.writableLength === 0);
  return writes * chunk.length;
}

function test(secure, onConnection) {
  const server = secure ?
    tls.createServer({
      key: fixtures.readKey('agent1-key.pem'),
      cert: fixtures.readKey('agent1-cert.pem'),
    }) :
    net.createServer();
  let client;

  const event = secure ? 'secureConnection' : 'connection';
  server.on(event, common.mustCall((socket) => {
    server.close();
    onConnection(socket, client);
  }));
  server.listen(0, common.mustCall(() => {
    const { port } = server.address();
    client = secure ?
      tls.connect({ port, rejectUnauthorized: false }) :
      net.connect(port);
  }));
}

function handshake(socket) {
  return http2.performServerHandshake(socket).on('close', common.mustCall());
}

for (const secure of [false, true]) {
  // The session works once the earlier writes are done.
  test(secure, common.mustCall((socket, client) => {
    let padding = writeUntilPending(socket);
    socket.write(marker, common.mustSucceed());
    const session = handshake(socket);
    session.on('stream', common.mustCall((stream) => {
      stream.respond();
      stream.end('ok');
    }));

    let rest = Buffer.alloc(0);
    const onData = common.mustCallAtLeast((data) => {
      const skip = Math.min(padding, data.length);
      padding -= skip;
      rest = Buffer.concat([rest, data.subarray(skip)]);
      if (rest.length < marker.length)
        return;
      assert.deepStrictEqual(rest.subarray(0, marker.length), marker);
      client.off('data', onData).pause();
      client.unshift(rest.subarray(marker.length));

      const clientSession = http2.connect('http://localhost', {
        createConnection: () => client,
      });
      const req = clientSession.request();
      req.setEncoding('utf8');
      req.on('data', common.mustCall((body) => {
        assert.strictEqual(body, 'ok');
      }));
      req.on('end', common.mustCall(() => clientSession.close()));
    });
    client.on('data', onData);
  }));

  // Data from the peer that arrives in the meantime is not lost.
  test(secure, common.mustCall((socket, client) => {
    writeUntilPending(socket);
    socket.unshift(kClientMagic.subarray(0, 10));
    const session = handshake(socket);
    session.on('error', common.mustNotCall());
    session.on('remoteSettings', common.mustCall(() => session.destroy()));
    client.write(kClientMagic.subarray(10));
    client.write(Buffer.from([0, 0, 0, 4, 0, 0, 0, 0, 0]));  // Empty SETTINGS.
    setImmediate(() => client.resume());
  }));

  // The session is destroyed while it waits for the socket.
  test(secure, common.mustCall((socket, client) => {
    writeUntilPending(socket);
    handshake(socket).destroy();
    client.on('error', () => {}).resume();
  }));

  // The socket is destroyed while the session waits for it.
  test(secure, common.mustCall((socket, client) => {
    writeUntilPending(socket);
    handshake(socket).on('close', () => client.destroy());
    process.nextTick(() => socket.destroy());
    client.on('error', () => {});
  }));
}
