'use strict';

// The callback and promise APIs, including waits and aborts.

const common = require('../common');
if (common.isAIX || common.isIBMi) common.skip('flock() is not available');

const assert = require('assert');
const fs = require('fs');
const { setTimeout: sleep } = require('timers/promises');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();
const file = tmpdir.resolve('lock');
fs.writeFileSync(file, '');

const open = () => fs.promises.open(file, 'r+');

async function callbackApi() {
  const a = fs.openSync(file, 'r+');
  const b = fs.openSync(file, 'r+');

  // An uncontended lock calls back asynchronously.
  let sync = true;
  await new Promise((resolve) => {
    fs.lock(a, common.mustSucceed(() => {
      assert.strictEqual(sync, false);
      resolve();
    }));
    sync = false;
  });

  await new Promise((resolve) => {
    fs.tryLock(b, { mode: 'shared' }, common.mustSucceed((acquired) => {
      assert.strictEqual(acquired, false);
      resolve();
    }));
  });

  // A contended lock waits until the holder releases it.
  let released = false;
  const waited = new Promise((resolve) => {
    fs.lock(b, { mode: 'exclusive' }, common.mustSucceed(() => {
      assert.strictEqual(released, true);
      resolve();
    }));
  });
  await sleep(50);
  released = true;
  await new Promise((resolve) => fs.unlock(a, common.mustSucceed(resolve)));
  await waited;
  assert.strictEqual(fs.tryLockSync(a), false);

  fs.closeSync(a);
  fs.closeSync(b);

  fs.lock(a, common.mustCall((err) => {
    assert.strictEqual(err.code, 'EBADF');
    assert.strictEqual(err.syscall, 'lock');
  }));
  fs.tryLock(a, common.mustCall((err) => assert.strictEqual(err.code, 'EBADF')));
  fs.unlock(a, common.mustCall((err) => assert.strictEqual(err.code, 'EBADF')));
  assert.throws(() => fs.lock(a), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => fs.lock(a, { mode: 'read' }, common.mustNotCall()),
                { code: 'ERR_INVALID_ARG_VALUE' });
}

async function promiseApi() {
  const a = await open();
  const b = await open();

  assert.notStrictEqual(await a.tryLock(), null);
  assert.strictEqual(await b.tryLock(), null);

  // The lock on b waits until a releases it.
  let released = false;
  const waited = b.lock().then(() => assert.strictEqual(released, true));
  // While b's lock() is pending, b.tryLock() reports the lock as held elsewhere.
  assert.strictEqual(await b.tryLock(), null);
  await sleep(50);
  released = true;
  await a.unlock();
  await waited;
  assert.strictEqual(await a.tryLock(), null);

  // Disposing a handle releases its lock.
  {
    await using c = await open();
    await b.close();
    await c.lock();
    assert.strictEqual(await a.tryLock(), null);
  }
  assert.notStrictEqual(await a.tryLock(), null);

  await assert.rejects(a.lock({ mode: 'read' }), { code: 'ERR_INVALID_ARG_VALUE' });
  await assert.rejects(a.lock({ signal: 'x' }), { code: 'ERR_INVALID_ARG_TYPE' });
  await a.close();
  await assert.rejects(a.lock(), { code: 'EBADF', syscall: 'lock' });
  await assert.rejects(a.tryLock(), { code: 'EBADF', syscall: 'tryLock' });
  await assert.rejects(a.unlock(), { code: 'EBADF', syscall: 'unlock' });
}

async function abort() {
  const a = await open();
  const b = await open();
  await a.lock();

  // An already aborted signal rejects at once.
  await assert.rejects(b.lock({ signal: AbortSignal.abort('early') }), {
    name: 'AbortError',
    cause: 'early',
  });

  // Aborting a pending wait rejects it without waiting for the lock.
  const controller = new AbortController();
  const pending = b.lock({ signal: controller.signal });
  await sleep(20);
  controller.abort('late');
  await assert.rejects(pending, { name: 'AbortError', cause: 'late' });

  // Requests queued behind the aborted wait still work once a releases.
  // The aborted wait's thread takes the lock, releases it, and then the
  // next request on b runs.
  assert.strictEqual(await b.tryLock(), null);
  const next = b.lock();
  await sleep(20);
  await a.unlock();
  await next;
  assert.strictEqual(await a.tryLock(), null);

  // Aborting a request queued behind another one on the same handle.
  await b.unlock();
  await a.lock();
  const first = b.lock();
  const queued = new AbortController();
  const second = b.lock({ signal: queued.signal });
  queued.abort();
  await assert.rejects(second, { name: 'AbortError' });
  await a.unlock();
  await first;

  // On Windows, aborting interrupts the wait (CancelSynchronousIo()), so the
  // handle is free again before the holder releases. Elsewhere the wait runs
  // until it gets the lock, and tryLock() on the handle reports the lock as
  // held until then.
  await b.unlock();
  await a.lock({ mode: 'shared' });
  const interrupted = new AbortController();
  const waiting = b.lock({ signal: interrupted.signal });
  await sleep(50);
  interrupted.abort();
  await assert.rejects(waiting, { name: 'AbortError' });
  if (common.isWindows) {
    // If the abort came before the thread started waiting, nothing could be
    // interrupted, and the wait runs until a releases. That's rare, so give
    // the interrupt a few seconds before falling back to releasing a.
    let freed = false;
    for (const deadline = Date.now() + 5_000; Date.now() < deadline;) {
      if (await b.tryLock({ mode: 'shared' })) {
        freed = true;
        break;
      }
      await sleep(10);
    }
    if (!freed) await a.unlock();
  } else {
    assert.strictEqual(await b.tryLock({ mode: 'shared' }), null);
  }

  await a.close();
  await b.close();
}

async function disposable() {
  const a = await open();
  const b = await open();

  // Disposing the lock object releases the lock and leaves the file open.
  {
    await using lock = await a.lock();
    assert.strictEqual(typeof lock.unlock, 'function');
    assert.strictEqual(await b.tryLock(), null);
  }
  assert.notStrictEqual(a.fd, -1);
  {
    // tryLock() resolves to a lock object too, or to null, which `await
    // using` accepts.
    await using lock = await b.tryLock();
    assert.notStrictEqual(lock, null);
    await using none = await a.tryLock();
    assert.strictEqual(none, null);
  }

  // Releasing twice is fine.
  const twice = await a.lock();
  await twice.unlock();
  await twice.unlock();
  assert.notStrictEqual(await b.tryLock(), null);
  await b.unlock();

  // A lock object only releases the lock it took. After the handle is locked
  // again, or unlocked and locked again, an older one does nothing.
  const shared = await a.lock({ mode: 'shared' });
  const exclusive = await a.lock();
  await shared.unlock();
  assert.strictEqual(await b.tryLock({ mode: 'shared' }), null);
  await a.unlock();
  const relocked = await a.lock();
  await exclusive[Symbol.asyncDispose]();
  assert.strictEqual(await b.tryLock({ mode: 'shared' }), null);
  await relocked.unlock();
  assert.notStrictEqual(await b.tryLock(), null);
  await b.unlock();

  // Releasing after the file is closed does nothing instead of failing.
  const closing = await a.lock();
  await a.close();
  await closing.unlock();
  await b.close();
}

(async () => {
  await callbackApi();
  await promiseApi();
  await abort();
  await disposable();
})().then(common.mustCall());
