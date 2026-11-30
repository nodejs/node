'use strict';

// A pending write must survive its buffer being detached.

const common = require('../common');
const assert = require('node:assert');
const net = require('node:net');

const size = 4 * 1024 * 1024;

const server = net.createServer(common.mustCall((socket) => {
  const buf = Buffer.allocUnsafeSlow(size).fill('a');
  socket.write(buf);
  // The client is paused, so `buf` stays queued.
  assert.notStrictEqual(socket.writableLength, 0);
  // Detach and let other allocations reuse the memory.
  buf.buffer.transfer(1);
  const others = [];
  for (let i = 0; i < 8; i++)
    others.push(Buffer.allocUnsafeSlow(size).fill('b'));
  socket.end();
  socket.on('close', common.mustCall(() => {
    assert.strictEqual(others.length, 8);
    server.close();
  }));
}));

server.listen(0, common.mustCall(() => {
  const client = net.connect(server.address().port);
  client.pause();
  setTimeout(() => client.resume(), common.platformTimeout(200));
  let received = 0;
  client.on('data', common.mustCallAtLeast((chunk) => {
    received += chunk.length;
    assert.strictEqual(chunk.indexOf('b'), -1);
  }));
  client.on('end', common.mustCall(() => {
    assert.strictEqual(received, size);
  }));
}));
