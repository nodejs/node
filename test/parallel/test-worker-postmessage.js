'use strict';
const common = require('../common');
const assert = require('assert');
const { MessagePort, Worker, parentPort, workerData } = require('worker_threads');

if (workerData === 'receiver') {
  const received = [];
  parentPort.on('message', common.mustCall((value) => {
    received.push(value);
    if (received.length === 3) {
      assert.strictEqual(received[0], undefined);
      assert.strictEqual(new Uint8Array(received[1])[0], 42);
      assert.strictEqual(received[2], 'last');
      parentPort.close();
    }
  }, 3));
  return;
}

assert.strictEqual(Worker.prototype.postMessage.length, 0);
const worker = new Worker(__filename, { workerData: 'receiver' });
const buffer = new Uint8Array([42]).buffer;
const transferList = [buffer];

// The native method ignores extra arguments, but a wrapper can observe them.
const forwarded = [];
const original = MessagePort.prototype.postMessage;
MessagePort.prototype.postMessage = function(...args) {
  forwarded.push(args);
  return Reflect.apply(original, this, args);
};
try {
  assert.throws(() => worker.postMessage(), { code: 'ERR_MISSING_ARGS' });
  assert.strictEqual(worker.postMessage(undefined), undefined);
  assert.strictEqual(worker.postMessage(buffer, transferList), undefined);
  assert.strictEqual(buffer.byteLength, 0);
  assert.strictEqual(worker.postMessage('last', undefined, 'extra'), undefined);
} finally {
  MessagePort.prototype.postMessage = original;
}
assert.deepStrictEqual(forwarded, [
  [], [undefined], [buffer, transferList], ['last', undefined, 'extra'],
]);

worker.on('exit', common.mustCall((code) => {
  assert.strictEqual(code, 0);
  assert.strictEqual(worker.postMessage(), undefined);
}));
