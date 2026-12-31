'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const http2 = require('http2');
const net = require('net');

// Streams that have been destroyed, or whose session has been destroyed,
// before the 'stream' event is dispatched must not be emitted.

const preface = Buffer.from('PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n');
const settings = Buffer.from('000000040000000000', 'hex');

function headers(id) {
  // :method GET, :scheme http, :path /, :authority localhost with
  // END_STREAM and END_HEADERS.
  const frame = Buffer.concat([
    Buffer.from('00000e010500000000828684', 'hex'),
    Buffer.from([0x41, 9]),
    Buffer.from('localhost'),
  ]);
  frame.writeUInt32BE(id, 5);
  return frame;
}

function rstStream(id) {
  const frame = Buffer.from('00000403000000000000000008', 'hex');
  frame.writeUInt32BE(id, 5);
  return frame;
}

// Hands the connection to the HTTP/2 server only once all the given bytes
// are buffered on the socket, so that the session processes them in the
// nextTick scheduled by its constructor.
function test(payload, h2Server) {
  const rawServer = net.createServer(common.mustCall(function listener(socket) {
    const data = socket.read(payload.length);
    if (!data) {
      socket.once('readable', () => listener(socket));
      return;
    }
    socket.unshift(data);
    h2Server.emit('connection', socket);
  }));

  rawServer.listen(0, common.mustCall(() => {
    const client = net.connect(rawServer.address().port, () => {
      client.end(payload);
    });
    client.on('error', () => {});
    client.resume();
    client.on('close', common.mustCall(() => rawServer.close()));
  }));
}

{
  // Stream reset by the peer before the 'stream' event is dispatched.
  const server = http2.createServer();
  server.on('stream', common.mustNotCall());
  server.on('request', common.mustNotCall());
  server.on('session', common.mustCall((session) => {
    setImmediate(() => session.destroy());
  }));
  test(Buffer.concat([preface, settings, headers(1), rstStream(1)]), server);
}

{
  // Session destroyed by the listener of an earlier stream.
  const server = http2.createServer();
  server.on('stream', common.mustCall((stream) => {
    assert.strictEqual(stream.id, 1);
    stream.session.destroy();
  }));
  test(Buffer.concat([preface, settings, headers(1), headers(3)]), server);
}
