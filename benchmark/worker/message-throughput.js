'use strict';
const common = require('../common.js');
const assert = require('node:assert');
const { Worker } = require('node:worker_threads');

const bench = common.createBenchmark(main, {
  workers: [1, 4],
  payload: ['string', 'object'],
  inFlight: [256],
  n: [5e5],
});

function main({ workers, payload, inFlight, n }) {
  for (const value of [workers, inFlight, n])
    assert(Number.isSafeInteger(value) && value > 0);
  assert(n >= workers, 'Each worker must receive at least one message');
  assert(payload === 'string' || payload === 'object');
  const message = payload === 'string' ? 'hello world!' :
    { action: 'pewpewpew', powerLevel: 9001 };
  const workerPath = require.resolve('../fixtures/echo.worker.js');
  const pool = [];
  let ready = 0;
  let sent = 0;
  let received = 0;

  for (let i = 0; i < workers; i++) {
    const worker = new Worker(workerPath);
    pool.push(worker);
    // Wait for a round trip on every worker before starting the timer.
    worker.on('message', onReady);
    worker.postMessage(null);
  }

  function onReady(reply) {
    // Watch mode can report the fixture path before the first echo.
    if (reply !== null) return;
    this.off('message', onReady);
    if (++ready !== workers) return;
    for (const worker of pool) worker.on('message', onMessage);
    bench.start();
    const initial = Math.min(n, workers * inFlight);
    for (; sent < initial; sent++) {
      pool[sent % workers].postMessage(message);
    }
  }

  function onMessage() {
    // Unlike echo.js, replenish each worker's queue without a batch barrier.
    if (sent < n) {
      this.postMessage(message);
      sent++;
    }
    if (++received === n) {
      bench.end(n);
      for (const worker of pool) worker.unref();
    }
  }
}
