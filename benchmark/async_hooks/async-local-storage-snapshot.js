'use strict';
const common = require('../common.js');
const assert = require('assert');
const { AsyncLocalStorage, createHook } = require('async_hooks');

const bench = common.createBenchmark(main, {
  n: [1e6],
  operation: ['capture', 'call', 'capture-and-call'],
  hooks: [0, 1],
});

function main({ n, operation, hooks }) {
  const storage = new AsyncLocalStorage();
  const read = () => storage.getStore();
  const hook = hooks ? createHook({ init() {}, before() {}, after() {} }).enable() : null;

  if (operation === 'capture') {
    // Let the snapshots escape without retaining all of them.
    const snapshots = new Array(256);
    storage.enterWith(1);
    bench.start();
    for (let i = 0; i < n; i++) {
      snapshots[i % snapshots.length] = AsyncLocalStorage.snapshot();
    }
    bench.end(n);
    storage.enterWith(0);
    assert.strictEqual(snapshots[0](read), 1);
  } else if (operation === 'call') {
    let sum = 0;
    const snapshot = storage.run(1, AsyncLocalStorage.snapshot);
    bench.start();
    for (let i = 0; i < n; i++) {
      sum += snapshot(read);
    }
    bench.end(n);
    assert.strictEqual(sum, n);
  } else {
    let sum = 0;
    storage.enterWith(1);
    bench.start();
    for (let i = 0; i < n; i++) {
      sum += AsyncLocalStorage.snapshot()(read);
    }
    bench.end(n);
    assert.strictEqual(sum, n);
  }

  hook?.disable();
}
