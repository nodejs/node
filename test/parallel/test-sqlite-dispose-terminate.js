'use strict';

// Disposing a database finalizes its statements, which can run user code such
// as the `finally` block of a virtual table generator. If that code terminates
// the worker, disposal must let the termination propagate instead of aborting
// the whole process.

const common = require('../common');
common.skipIfSQLiteMissing();

const assert = require('node:assert');
const { Worker } = require('node:worker_threads');

function workerSource(onFinally) {
  return `
    const { parentPort } = require('node:worker_threads');
    const { DatabaseSync } = require('node:sqlite');
    const db = new DatabaseSync(':memory:');
    db.createModule('gen', {
      columns: [{ name: 'v', type: 'INTEGER' }],
      *rows() {
        try {
          yield [1];
          yield [2];
        } finally {
          ${onFinally}
        }
      },
    });
    db.prepare('SELECT * FROM gen').iterate().next();
    db[Symbol.dispose]();
    parentPort.postMessage('unreachable');
  `;
}

{
  // process.exit() inside the worker while the database is being disposed.
  const worker = new Worker(workerSource('process.exit(0);'), { eval: true });
  worker.on('message', common.mustNotCall());
  worker.on('error', common.mustNotCall());
  worker.on('exit', common.mustCall((code) => {
    assert.strictEqual(code, 0);
  }));
}

{
  // worker.terminate() while the database is being disposed.
  const worker = new Worker(workerSource(`
    parentPort.postMessage('in finally');
    while (true);
  `), { eval: true });
  worker.on('message', common.mustCall((message) => {
    assert.strictEqual(message, 'in finally');
    worker.terminate();
  }));
  worker.on('error', common.mustNotCall());
  worker.on('exit', common.mustCall((code) => {
    assert.strictEqual(code, 1);
  }));
}
