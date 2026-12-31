// Flags: --expose-gc
'use strict';
const { skipIfSQLiteMissing } = require('../common');
skipIfSQLiteMissing();
const assert = require('node:assert');
const { once } = require('node:events');
const { spawnSyncAndAssert } = require('../common/child_process');
const { gcUntil } = require('../common/gc');
const { Database } = require('node:sqlite');
const { test } = require('node:test');
const { setImmediate } = require('node:timers/promises');
const { Worker } = require('node:worker_threads');

const warnings = [];
process.on('warning', (warning) => {
  if (warning.code === 'SQLITE_DATABASE_GC_CLOSE') warnings.push(warning);
});

async function collect(ref) {
  await gcUntil('database collected', () => ref.deref() === undefined);
  // The warning is emitted on the immediate queue after collection.
  await setImmediate();
}

test('warns when an open database is closed on GC', async () => {
  warnings.length = 0;
  await collect(new WeakRef(new Database(':memory:')));
  assert.strictEqual(warnings.length, 1);
  assert.strictEqual(warnings[0].name, 'Warning');
  assert.match(warnings[0].message, /Closing SQLite database ':memory:'/);
  assert.doesNotMatch(warnings[0].message, /rolled back/);
});

test('mentions the rollback of an unfinished transaction', async () => {
  warnings.length = 0;
  const create = () => {
    const db = new Database(':memory:');
    db.exec('BEGIN; CREATE TABLE t (x)');
    return new WeakRef(db);
  };
  await collect(create());
  assert.strictEqual(warnings.length, 1);
  assert.match(warnings[0].message, /An unfinished transaction was rolled back\.$/);
});

test('does not warn for databases closed explicitly', async () => {
  warnings.length = 0;
  const closed = () => {
    const db = new Database(':memory:');
    db.close();
    return new WeakRef(db);
  };
  const neverOpened = () => {
    return new WeakRef(new Database(':memory:', { open: false }));
  };
  const disposed = () => {
    using db = new Database(':memory:');
    return new WeakRef(db);
  };
  for (const create of [closed, neverOpened, disposed]) {
    await collect(create());
  }
  assert.strictEqual(warnings.length, 0);
});

test('a live statement keeps its database open', async () => {
  warnings.length = 0;
  let db = new Database(':memory:');
  const dbRef = new WeakRef(db);
  let stmt = db.prepare('SELECT 1');
  db = null;
  for (let i = 0; i < 3; i++) {
    await global.gc();
    await setImmediate();
  }
  assert.notStrictEqual(dbRef.deref(), undefined);
  assert.strictEqual(warnings.length, 0);
  assert.deepStrictEqual(stmt.get(), { __proto__: null, 1: 1 });

  stmt = null;
  await collect(dbRef);
  assert.strictEqual(warnings.length, 1);
});

test('does not warn for databases open at exit', () => {
  spawnSyncAndAssert(process.execPath, [
    '-e',
    'globalThis.db = new (require("node:sqlite").Database)(":memory:");',
  ], {
    stderr: '',
  });
});

test('does not warn for databases open at worker teardown', async () => {
  const open = `
    const { parentPort } = require('node:worker_threads');
    globalThis.db = new (require('node:sqlite').Database)(':memory:');
    parentPort.postMessage('open');
  `;
  const cases = [
    { code: open },
    { code: `${open} process.exit();` },
    { code: `${open} setInterval(() => {}, 1000);`, terminate: true },
  ];
  for (const { code, terminate } of cases) {
    const worker = new Worker(code, { eval: true, stderr: true });
    let stderr = '';
    worker.stderr.setEncoding('utf8').on('data', (chunk) => stderr += chunk);
    const stderrEnded = once(worker.stderr, 'end');
    const exited = once(worker, 'exit');
    await once(worker, 'message');
    if (terminate) await worker.terminate();
    await Promise.all([exited, stderrEnded]);
    assert.strictEqual(stderr, '');
  }
});
