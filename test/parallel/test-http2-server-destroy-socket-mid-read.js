'use strict';

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const http2 = require('http2');
const net = require('net');

// The socket is destroyed while frames from the same read are still to be
// processed. None of them must reach the application.

// HEADERS without END_STREAM, two DATA frames and trailing HEADERS for
// stream 1, then HEADERS without END_STREAM and DATA for stream 3.
const input = Buffer.concat([
  Buffer.from('PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n'),
  Buffer.from('000000040000000000', 'hex'),
  Buffer.from('000006010400000001828784010161', 'hex'),
  Buffer.from('0000020000000000016869', 'hex'),
  Buffer.from('0000020000000000016869', 'hex'),
  Buffer.from('0000070105000000010003782d740131', 'hex'),
  Buffer.from('000006010400000003828784010161', 'hex'),
  Buffer.from('0000020001000000036869', 'hex'),
]);

function run(destroyOnData) {
  const server = http2.createServer();

  let socket;
  server.on('connection', (value) => {
    socket = value;
  });

  server.on('stream', common.mustCall((stream) => {
    stream.on('data', destroyOnData ? common.mustCall((chunk) => {
      assert.strictEqual(chunk.toString(), 'hi');
      socket.destroy();
    }, 1) : common.mustNotCall());
    stream.on('trailers', common.mustNotCall());
    stream.on('close', common.mustCall(() => {
      assert.strictEqual(stream.rstCode, http2.constants.NGHTTP2_CANCEL);
    }));
    if (!destroyOnData)
      socket.destroy();
  }, 1));

  server.listen(0, '127.0.0.1', common.mustCall(() => {
    const client = net.connect(server.address().port, '127.0.0.1', () => {
      client.end(input);
    });

    client.resume();
    client.on('error', () => {});
    client.on('close', common.mustCall(() => server.close()));
  }));
}

run(false);
run(true);
