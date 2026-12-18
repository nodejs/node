'use strict';

// Locks across processes and threads, and waits that must not block the
// libuv threadpool.

const common = require('../common');
if (common.isAIX || common.isIBMi) common.skip('flock() is not available');

const assert = require('assert');
const { spawn, spawnSync } = require('child_process');
const fs = require('fs');
const { once } = require('events');
const { Worker } = require('worker_threads');
const fixtures = require('../common/fixtures');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();
const file = tmpdir.resolve('lock');
fs.writeFileSync(file, '');

// Starts a process that locks the file and then waits forever.
async function startHolder() {
  const child = spawn(process.execPath, [fixtures.path('fs-lock', 'holder.js'), file],
                      { stdio: ['ignore', 'pipe', 'inherit'] });
  const [data] = await once(child.stdout, 'data');
  assert.strictEqual(data.toString(), 'locked');
  return child;
}

async function crashedHolder() {
  // The OS releases the lock of a process that is killed.
  const child = await startHolder();
  const fd = fs.openSync(file, 'r+');
  assert.strictEqual(fs.tryLockSync(fd), false);

  const fh = await fs.promises.open(file, 'r+');
  const waited = fh.lock();
  child.kill('SIGKILL');
  await waited;
  assert.strictEqual(fs.tryLockSync(fd), false);
  await fh.close();
  assert.strictEqual(fs.tryLockSync(fd), true);
  fs.closeSync(fd);
}

async function worker() {
  // Worker threads open the file separately, so their locks conflict.
  const fd = fs.openSync(file, 'r+');
  fs.lockSync(fd);
  const w = new Worker(fixtures.path('fs-lock', 'worker-lock.js'), { workerData: file });
  const [acquired] = await once(w, 'message');
  assert.strictEqual(acquired, false);
  fs.unlockSync(fd);
  const [message] = await once(w, 'message');
  assert.strictEqual(message, 'locked');
  assert.strictEqual(fs.tryLockSync(fd), false);
  await w.terminate();
  // Terminating the worker closes its fds and releases its lock.
  assert.strictEqual(fs.tryLockSync(fd), true);
  fs.closeSync(fd);
}

async function workerExitsWhileWaiting() {
  // A worker can exit while its wait is pending on another thread.
  const fd = fs.openSync(file, 'r+');
  fs.lockSync(fd);
  const w = new Worker(fixtures.path('fs-lock', 'worker-wait.js'), { workerData: file });
  await once(w, 'message');
  await w.terminate();
  fs.unlockSync(fd);
  // The abandoned wait may briefly take the lock before releasing it.
  const fh = await fs.promises.open(file, 'r+');
  await fh.lock();
  await fh.close();
  fs.closeSync(fd);
}

function threadpoolNotBlocked() {
  // With one threadpool thread, pending waits must not stop other fs calls.
  const child = spawnSync(process.execPath, [fixtures.path('fs-lock', 'threadpool.js'), file], {
    env: { ...process.env, UV_THREADPOOL_SIZE: '1' },
    encoding: 'utf8',
    timeout: 20_000,
  });
  assert.strictEqual(child.stderr, '');
  assert.strictEqual(child.stdout.trim(), 'ok');
  assert.strictEqual(child.status, 0);
}

function abortedWaitDoesNotKeepProcessAlive() {
  const child = spawnSync(process.execPath, [fixtures.path('fs-lock', 'aborted-wait.js'), file],
                          { encoding: 'utf8', timeout: 10_000 });
  assert.strictEqual(child.stderr, '');
  assert.strictEqual(child.stdout.trim(), 'AbortError');
  assert.strictEqual(child.status, 0);
}

function pendingWaitKeepsProcessAlive() {
  // A pending wait keeps the event loop alive until the lock is acquired.
  const child = spawnSync(process.execPath, [fixtures.path('fs-lock', 'pending-wait.js'), file],
                          { encoding: 'utf8', timeout: 10_000 });
  assert.strictEqual(child.stderr, '');
  assert.strictEqual(child.stdout.trim(), 'locked');
  assert.strictEqual(child.status, 0);
}

(async () => {
  await crashedHolder();
  await worker();
  await workerExitsWhileWaiting();
  threadpoolNotBlocked();
  abortedWaitDoesNotKeepProcessAlive();
  pendingWaitKeepsProcessAlive();
})().then(common.mustCall());
