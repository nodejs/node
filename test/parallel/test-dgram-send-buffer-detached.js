// Flags: --test-udp-no-try-send
'use strict';

// A pending send must survive its buffers being detached.

const common = require('../common');
const assert = require('node:assert');
const dgram = require('node:dgram');

const size = 1024;
const count = 4;

const receiver = dgram.createSocket('udp4');
const sender = dgram.createSocket('udp4');

let received = 0;
receiver.on('message', common.mustCall((msg) => {
  assert.strictEqual(msg.length, size);
  assert.strictEqual(msg.indexOf('b'), -1);
  if (++received === count + 1) {
    sender.close();
    receiver.close();
  }
}, count + 1));

receiver.bind(0, '127.0.0.1', common.mustCall(() => {
  const { port } = receiver.address();

  sender.send(Buffer.alloc(size, 'a'), port, '127.0.0.1', common.mustSucceed(() => {
    // A send started from a send callback is queued by libuv instead of being
    // written right away, so its buffers are read only after this returns.
    const buffers = [];
    for (let i = 0; i < count; i++) {
      const buf = Buffer.allocUnsafeSlow(size).fill('a');
      sender.send(buf, port, '127.0.0.1', common.mustSucceed());
      buffers.push(buf);
    }

    // The sends reach libuv after the address lookups, which complete on the
    // next tick. Detach the buffers right after that, then let other
    // allocations reuse the memory.
    process.nextTick(common.mustCall(() => {
      const others = [];
      for (const buf of buffers) {
        buf.buffer.transfer(1);
        others.push(Buffer.allocUnsafeSlow(size).fill('b'));
        others.push(Buffer.allocUnsafeSlow(size).fill('b'));
      }
      assert.strictEqual(others.length, count * 2);
    }));
  }));
}));
