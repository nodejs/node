'use strict';

// A pending write must survive its buffers being detached.

const common = require('../common');
const assert = require('node:assert');
const net = require('node:net');

const total = 16 * 1024 * 1024;

function detachAndReuse(buffers) {
  // Detach and let other allocations reuse the memory.
  const others = [];
  for (const buf of buffers) {
    const { byteLength } = buf.buffer;
    buf.buffer.transfer(1);
    others.push(Buffer.allocUnsafeSlow(byteLength).fill('b'));
    others.push(Buffer.allocUnsafeSlow(byteLength).fill('b'));
  }
  return others;
}

function test(write, length) {
  const { promise, resolve } = Promise.withResolvers();
  let expected = 0;
  const server = net.createServer(common.mustCall((socket) => {
    // Windows can flush a write of any size synchronously.
    let buffers;
    do {
      buffers = write(socket);
      expected += length;
    } while (socket.writableLength === 0);
    assert.strictEqual(socket.writableLength, length);
    const others = detachAndReuse(buffers);
    socket.end();
    socket.on('close', common.mustCall(() => {
      assert.strictEqual(others.length, buffers.length * 2);
      server.close(resolve);
    }));
  }));

  server.listen(0, common.mustCall(() => {
    const client = net.connect(server.address().port);
    let received = 0;
    client.on('data', common.mustCallAtLeast((chunk) => {
      received += chunk.length;
      assert.strictEqual(chunk.indexOf('b'), -1);
    }));
    client.on('end', common.mustCall(() => {
      assert.strictEqual(received, expected);
    }));
  }));
  return promise;
}

function alloc(count) {
  const buffers = [];
  for (let i = 0; i < count; i++)
    buffers.push(Buffer.allocUnsafeSlow(total / count).fill('a'));
  return buffers;
}

(async () => {
  await test((socket) => {
    const buffers = alloc(1);
    socket.write(buffers[0]);
    return buffers;
  }, total);

  // writev(), buffers only.
  await test((socket) => {
    const buffers = alloc(4);
    const half = buffers[0].length / 2;
    socket.cork();
    socket.write(buffers[0].subarray(0, half));
    socket.write(buffers[0].subarray(half));
    for (let i = 1; i < buffers.length; i++)
      socket.write(buffers[i]);
    socket.uncork();
    return buffers;
  }, total);

  // writev(), buffers and strings.
  const string = 'a'.repeat(1024);
  await test((socket) => {
    const buffers = alloc(4);
    socket.cork();
    socket.write(string);
    for (const buf of buffers) {
      socket.write(buf);
      socket.write(string, 'latin1');
    }
    socket.uncork();
    return buffers;
  }, total + string.length * 5);
})().then(common.mustCall());
