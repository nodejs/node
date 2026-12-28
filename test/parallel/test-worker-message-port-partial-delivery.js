'use strict';
const common = require('../common');
const assert = require('assert');
const {
  MessageChannel, receiveMessageOnPort, Worker,
} = require('worker_threads');

// A port takes several queued messages at a time. Test that the ones it has not
// delivered yet stay in order, and are not lost, when a listener changes
// how the port receives halfway through.

function post(port, from, to) {
  for (let i = from; i <= to; i++) port.postMessage(i);
}

// Reading synchronously from within a listener continues where it is, and
// messages sent meanwhile come last.
{
  const { port1, port2 } = new MessageChannel();
  const received = [];
  post(port1, 1, 4);
  port2.on('message', common.mustCall((message) => {
    received.push(message);
    if (message === 1) {
      post(port1, 5, 6);
      received.push(receiveMessageOnPort(port2).message);
    }
    if (message === 6) {
      assert.deepStrictEqual(received, [1, 2, 3, 4, 5, 6]);
      assert.strictEqual(receiveMessageOnPort(port2), undefined);
      port1.close();
    }
  }, 5));
}

// Removing the listener pauses the port, and adding one resumes it.
{
  const { port1, port2 } = new MessageChannel();
  post(port1, 1, 3);
  port2.once('message', common.mustCall((message) => {
    assert.strictEqual(message, 1);
    setImmediate(common.mustCall(() => {
      post(port1, 4, 4);
      const received = [];
      port2.on('message', common.mustCall((message) => {
        received.push(message);
        if (message === 4) {
          assert.deepStrictEqual(received, [2, 3, 4]);
          port1.close();
        }
      }, 3));
    }));
  }));
}

// Messages sent before the other side closed are still delivered.
{
  const { port1, port2 } = new MessageChannel();
  const received = [];
  post(port1, 1, 2);
  port2.on('message', common.mustCall((message) => {
    received.push(message);
    if (message === 1) {
      post(port1, 3, 3);
      port1.close();
    }
  }, 3));
  port2.on('close', common.mustCall(() => {
    assert.deepStrictEqual(received, [1, 2, 3]);
  }));
}

// They are also delivered when the other side has finished closing before the
// port resumes.
{
  const { port1, port2 } = new MessageChannel();
  const received = [];
  post(port1, 1, 3);
  port2.once('message', common.mustCall((message) => {
    received.push(message);
    port1.on('close', common.mustCall(() => {
      port2.on('message', common.mustCall((message) => {
        received.push(message);
      }, 2));
    }));
    port1.close();
  }));
  port2.on('close', common.mustCall(() => {
    assert.deepStrictEqual(received, [1, 2, 3]);
  }));
}

// Transferring the port to another thread takes the rest along.
{
  const worker = new Worker(`
    const { parentPort } = require('worker_threads');
    parentPort.once('message', ({ port }) => {
      const received = [];
      port.on('message', (message) => {
        received.push(message);
        if (message === 5) {
          parentPort.postMessage(received);
          port.close();
        }
      });
    });
  `, { eval: true });
  worker.on('message', common.mustCall((received) => {
    assert.deepStrictEqual(received, [2, 3, 4, 5]);
  }));
  const { port1, port2 } = new MessageChannel();
  post(port1, 1, 3);
  port2.on('message', common.mustCall((message) => {
    assert.strictEqual(message, 1);
    post(port1, 4, 4);
    worker.postMessage({ port: port2 }, [port2]);
    post(port1, 5, 5);
  }));
}
