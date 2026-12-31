'use strict';

const common = require('../common');

// Tests the order in which Web Locks are granted, and what happens to a lock
// that is granted to a thread before the thread can call the callback.

const assert = require('node:assert');
const { once } = require('node:events');
const { test } = require('node:test');
const { Worker, threadId } = require('node:worker_threads');

const { locks } = navigator;

// Requests a lock and waits until the callback is called. Returns a function
// that releases the lock.
async function hold(name, options = {}) {
  const { promise: held, resolve: onHeld } = Promise.withResolvers();
  const { promise: gate, resolve: release } = Promise.withResolvers();
  const request = locks.request(name, options, () => {
    onHeld();
    return gate;
  });
  await held;
  return () => {
    release();
    return request;
  };
}

// Starts a worker that requests a lock. If block is true, it then blocks its
// event loop until flags[0] is set.
async function startWaiter(t, name, { mode = 'exclusive', block = false } = {}) {
  const flags = new Int32Array(new SharedArrayBuffer(8));
  const worker = new Worker(`
    const { parentPort, workerData } = require('node:worker_threads');
    const { name, mode, block, flags } = workerData;
    parentPort.on('message', () => {});
    navigator.locks.request(name, { mode }, () => {
      // The position of this callback among all of the callbacks.
      return Atomics.add(flags, 1, 1);
    }).then(
      (position) => parentPort.postMessage({ position }),
      (error) => parentPort.postMessage({ error: error.name }));
    navigator.locks.query().then(({ pending }) => {
      parentPort.postMessage(pending.length);
      // The message is already sent, so the main thread gets it regardless.
      if (block) Atomics.wait(flags, 0, 0);
    });
  `, { eval: true, workerData: { name, mode, block, flags } });
  t.after(() => {
    unblock();
    return worker.terminate();
  });
  function unblock() {
    Atomics.store(flags, 0, 1);
    Atomics.notify(flags, 0);
  }
  assert.deepStrictEqual(await once(worker, 'message'), [1]);
  return { worker, flags, unblock, result: once(worker, 'message') };
}

test('a shared request does not overtake an exclusive one', async (t) => {
  // The first request is from another thread, so that the thread that releases
  // the lock cannot take it out of the queue.
  const release = await hold('order');
  const { flags, result } = await startWaiter(t, 'order', { mode: 'shared' });
  const next = () => Atomics.add(flags, 1, 1);
  const requests = [
    locks.request('order', common.mustCall(next)),
    locks.request('order', { mode: 'shared' }, common.mustCall(next)),
    locks.request('order', { mode: 'shared' }, common.mustCall(next)),
    locks.request('order', common.mustCall(next)),
  ];
  await release();
  assert.deepStrictEqual(await result, [{ position: 0 }]);
  assert.deepStrictEqual(await Promise.all(requests), [1, 2, 3, 4]);
});

test('ifAvailable does not overtake a request that waits', async () => {
  const release = await hold('available', { mode: 'shared' });
  const options = { mode: 'shared', ifAvailable: true };
  await locks.request('available', options, common.mustCall((lock) => {
    assert.strictEqual(lock.mode, 'shared');
  }));
  const exclusive = locks.request('available', common.mustCall());
  await locks.request('available', options, common.mustCall((lock) => {
    assert.strictEqual(lock, null);
  }));
  await release();
  await exclusive;
});

test('releases a long queue without a deep call stack', async () => {
  const count = 20_000;
  const release = await hold('long');
  const order = [];
  const requests = Array.from({ length: count }, (_, i) =>
    locks.request('long', () => { order.push(i); }));
  await release();
  await Promise.all(requests);
  assert.deepStrictEqual(order, Array.from({ length: count }, (_, i) => i));
});

test('a callback that throws does not hold up the others', async () => {
  const release = await hold('throws');
  const error = new Error('callback failed');
  const results = Promise.allSettled([
    locks.request('throws', { mode: 'shared' }, () => { throw error; }),
    locks.request('throws', { mode: 'shared' }, () => 1),
    locks.request('throws', () => { throw error; }),
    locks.request('throws', () => 2),
  ]);
  await release();
  assert.deepStrictEqual(await results, [
    { status: 'rejected', reason: error },
    { status: 'fulfilled', value: 1 },
    { status: 'rejected', reason: error },
    { status: 'fulfilled', value: 2 },
  ]);
});

test('query() lists requests in order', async () => {
  const names = ['query-b', 'query-a', 'query-c'];
  const releases = [];
  for (const name of names) releases.push(await hold(name));
  const requests = [...names, ...names].map((name) =>
    locks.request(name, () => name));
  const { held, pending } = await locks.query();
  assert.deepStrictEqual(held.map(({ name }) => name), names);
  assert.deepStrictEqual(pending.map(({ name }) => name), [...names, ...names]);
  for (const release of releases) await release();
  assert.deepStrictEqual(await Promise.all(requests), [...names, ...names]);
  assert.deepStrictEqual(await locks.query(), { held: [], pending: [] });
});

test('query() lists the locks of all threads', async (t) => {
  const release = await hold('threads');
  const { worker, result } = await startWaiter(t, 'threads', { mode: 'shared' });
  const last = locks.request('threads', common.mustCall());
  const self = `node-${process.pid}-${threadId}`;
  const other = `node-${process.pid}-${worker.threadId}`;
  assert.deepStrictEqual(await locks.query(), {
    held: [{ name: 'threads', mode: 'exclusive', clientId: self }],
    pending: [
      { name: 'threads', mode: 'shared', clientId: other },
      { name: 'threads', mode: 'exclusive', clientId: self },
    ],
  });
  await release();
  await Promise.all([result, last]);
});

test('a lock can be aborted after it was granted', async () => {
  // Both of the shared locks are granted at once, but the callbacks are called
  // one after the other.
  const release = await hold('abort');
  const controller = new AbortController();
  const first = locks.request('abort', { mode: 'shared' }, common.mustCall(() => {
    controller.abort();
  }));
  const second = assert.rejects(
    locks.request('abort', { mode: 'shared', signal: controller.signal },
                  common.mustNotCall()),
    { name: 'AbortError' });
  const third = locks.request('abort', common.mustCall());
  await release();
  await Promise.all([first, second, third]);
});

test('a lock can be stolen from a thread that is busy', async (t) => {
  const release = await hold('steal-busy');
  const { unblock, result } = await startWaiter(t, 'steal-busy', { block: true });
  await release();
  // This does not have to wait until the thread notices it.
  await locks.request('steal-busy', { steal: true }, common.mustCall());
  await locks.request('steal-busy', common.mustCall());
  unblock();
  assert.deepStrictEqual(await result, [{ error: 'AbortError' }]);
});

test('a lock is released if a thread exits before its callback', async (t) => {
  const release = await hold('exit-busy');
  const { worker, flags } = await startWaiter(t, 'exit-busy', { block: true });
  await release();
  const request = locks.request('exit-busy', common.mustCall());
  await worker.terminate();
  await request;
  assert.strictEqual(flags[1], 0);
});
