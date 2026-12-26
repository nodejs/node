'use strict';

const common = require('../common');
const assert = require('node:assert');
const { spawn } = require('node:child_process');
const { once } = require('node:events');
const { setTimeout: delay } = require('node:timers/promises');
const { describe, it } = require('node:test');
const { Worker } = require('node:worker_threads');

describe('Web Locks with workers', () => {
  it('steals a lock held by another worker environment', async () => {
    let notifyAcquired;
    const acquired = new Promise((resolve) => {
      notifyAcquired = resolve;
    });
    const originalRequest = navigator.locks.request(
      'cross-environment-steal',
      common.mustCall(async () => {
        notifyAcquired();
        await new Promise(() => {});
      }),
    );
    const originalRejected = assert.rejects(
      originalRequest,
      { name: 'AbortError' },
    );

    await acquired;
    const worker = new Worker(`
      const { parentPort } = require('node:worker_threads');

      navigator.locks.request(
        'cross-environment-steal',
        { steal: true },
        () => 'stolen',
      ).then(
        (result) => parentPort.postMessage({ result }),
        (error) => parentPort.postMessage({ error: error.message }),
      );
    `, { eval: true });

    const [message] = await once(worker, 'message');
    assert.deepStrictEqual(message, { result: 'stolen' });
    await originalRejected;
    await worker.terminate();
  });

  it('rejects a stolen lock while its callback completes', async () => {
    const state = new Int32Array(new SharedArrayBuffer(4));
    const worker = new Worker(`
      const { parentPort, workerData } = require('node:worker_threads');
      const state = new Int32Array(workerData);

      parentPort.postMessage('ready');
      Atomics.wait(state, 0, 0);
      navigator.locks.request(
        'cross-environment-steal-release',
        { steal: true },
        () => {
          Atomics.store(state, 0, 2);
          Atomics.notify(state, 0);
        },
      ).then(() => parentPort.postMessage('stolen'));
    `, { eval: true, workerData: state.buffer });

    await once(worker, 'message');
    const stolen = once(worker, 'message');
    const originalRequest = navigator.locks.request(
      'cross-environment-steal-release',
      async () => {
        Atomics.store(state, 0, 1);
        Atomics.notify(state, 0);
        Atomics.wait(state, 0, 1);
      },
    );
    const originalRejected = assert.rejects(
      originalRequest,
      { name: 'AbortError' },
    );

    let timeout;
    await Promise.race([
      originalRejected,
      new Promise((resolve, reject) => {
        timeout = setTimeout(
          () => reject(new Error('stolen lock request did not settle')),
          common.platformTimeout(1000),
        );
      }),
    ]).finally(() => clearTimeout(timeout));
    assert.deepStrictEqual(await stolen, ['stolen']);
    await worker.terminate();
  });

  it('keeps a worker alive while its request is pending', async () => {
    let worker;
    let outcome;

    await navigator.locks.request('pending-worker-request', common.mustCall(async () => {
      worker = new Worker(`
        const { parentPort } = require('node:worker_threads');

        navigator.locks.request('pending-worker-request', () => {
          parentPort.postMessage('acquired');
        });
        navigator.locks.query().then(({ pending }) => {
          parentPort.postMessage({ state: 'queued', pending: pending.map(({ name }) => name) });
        });
      `, { eval: true });

      const [queued] = await once(worker, 'message');
      assert.deepStrictEqual(queued, {
        state: 'queued',
        pending: ['pending-worker-request'],
      });
      outcome = Promise.race([
        once(worker, 'message').then(([message]) => message),
        once(worker, 'exit').then(([code]) => `exit:${code}`),
      ]);
    }));

    assert.strictEqual(await outcome, 'acquired');
    await worker.terminate();
  });

  it('lets a worker exit after its pending request is aborted', async () => {
    let worker;

    await navigator.locks.request('aborted-worker-request', common.mustCall(async () => {
      worker = new Worker(`
        const { parentPort } = require('node:worker_threads');
        const controller = new AbortController();

        navigator.locks.request(
          'aborted-worker-request',
          { signal: controller.signal },
          () => parentPort.postMessage('acquired'),
        ).catch(async (error) => {
          const { pending } = await navigator.locks.query();
          parentPort.postMessage({ name: error.name, pending });
        });
        setImmediate(() => controller.abort());
      `, { eval: true });

      const exited = once(worker, 'exit').then(([code]) => code);
      const [message] = await once(worker, 'message');
      assert.deepStrictEqual(message, { name: 'AbortError', pending: [] });
      const exitCode = await Promise.race([
        exited,
        delay(common.platformTimeout(500), null, { ref: false }),
      ]);
      if (exitCode === null) {
        await worker.terminate();
      }
      assert.strictEqual(exitCode, 0);
    }));
  });

  it('unblocks a shared request in another worker after aborting an exclusive waiter', async (t) => {
    const name = 'aborted-exclusive-worker-request';
    await navigator.locks.request(name, { mode: 'shared' }, common.mustCall(async () => {
      const exclusive = new Worker(`
        const { parentPort, workerData } = require('node:worker_threads');
        const controller = new AbortController();
        parentPort.once('message', () => controller.abort());
        navigator.locks.request(workerData, {
          signal: controller.signal,
        }, () => {
          throw new Error('Exclusive lock must stay blocked');
        }).catch((error) => parentPort.postMessage(error.name));
        navigator.locks.query().then(({ pending }) => {
          parentPort.postMessage({ pending: pending.map(({ mode }) => mode) });
        });
      `, { eval: true, workerData: name });
      t.after(() => exclusive.terminate());
      assert.deepStrictEqual(await once(exclusive, 'message'), [{ pending: ['exclusive'] }]);

      const shared = new Worker(`
        const { parentPort, workerData } = require('node:worker_threads');
        navigator.locks.request(workerData, { mode: 'shared' }, () => {
          parentPort.postMessage('granted');
        });
        navigator.locks.query().then(({ pending }) => {
          parentPort.postMessage({ pending: pending.map(({ mode }) => mode) });
        });
      `, { eval: true, workerData: name });
      t.after(() => shared.terminate());
      assert.deepStrictEqual(await once(shared, 'message'), [{ pending: ['exclusive', 'shared'] }]);

      const granted = once(shared, 'message');
      exclusive.postMessage('abort');
      assert.deepStrictEqual(await once(exclusive, 'message'), ['AbortError']);
      assert.deepStrictEqual(await granted, ['granted']);
    }));
  });

  it('keeps the main thread alive for a pending request', async (t) => {
    const child = spawn(process.execPath, ['-e', `
      navigator.locks.request('pending-main-request', () => new Promise(() => {}));
      navigator.locks.request('pending-main-request', () => {
        throw new Error('Pending request must stay blocked');
      });
      navigator.locks.query().then(({ pending }) => {
        if (pending.length !== 1) process.exit(2);
        console.log('pending');
      });
    `]);
    const exited = once(child, 'exit');
    t.after(() => {
      if (child.exitCode === null && child.signalCode === null) {
        child.kill();
      }
    });

    let output = '';
    for await (const chunk of child.stdout) {
      output += chunk;
      if (output.includes('pending\n')) break;
    }
    assert.match(output, /pending\n/);

    await delay(common.platformTimeout(100));
    assert.strictEqual(child.exitCode, null);
    assert.strictEqual(child.signalCode, null);

    assert.strictEqual(child.kill(), true);
    assert.deepStrictEqual(await exited, [null, 'SIGTERM']);
  });

  async function checkExclusiveGrants(t, withSteal) {
    const workerCount = 9;
    const rounds = 500;
    const resourceCount = 4;
    const counters = new Int32Array(
      new SharedArrayBuffer(Int32Array.BYTES_PER_ELEMENT * resourceCount * 2),
    );
    const workerSource = `
      const { parentPort, workerData } = require('node:worker_threads');
      const counters = new Int32Array(workerData.counters);

      parentPort.on('message', async (message) => {
        if (message === 'close') {
          parentPort.close();
          return;
        }

        for (let i = 0; i < workerData.rounds; i++) {
          const resource = i % workerData.resourceCount;
          await navigator.locks.request(
            \`exclusive-race-\${resource}\`,
            workerData.steal ? { steal: true } : {},
            async () => {
              const active = Atomics.add(counters, resource, 1) + 1;
              if (!workerData.withSteal && active > 1) {
                Atomics.add(counters, workerData.resourceCount + resource, 1);
              }
              await new Promise(setImmediate);
              if (!workerData.withSteal) {
                Atomics.sub(counters, resource, 1);
              }
            },
          ).catch((error) => {
            if (!workerData.withSteal || error.name !== 'AbortError') throw error;
          });
        }

        parentPort.postMessage('done');
      });
      parentPort.postMessage('ready');
    `;
    const workers = Array.from({ length: workerCount }, (_, index) => new Worker(
      workerSource,
      {
        eval: true,
        workerData: {
          counters: counters.buffer,
          resourceCount,
          rounds,
          steal: withSteal && index === 0,
          withSteal,
        },
      },
    ));
    t.after(() => Promise.all(workers.map((worker) => worker.terminate())));

    await Promise.all(workers.map(async (worker) => {
      await once(worker, 'message');
      worker.postMessage('start');
      const [message] = await once(worker, 'message');
      assert.strictEqual(message, 'done');
    }));

    await Promise.all(workers.map(async (worker) => {
      worker.postMessage('close');
      await once(worker, 'exit');
    }));
    if (withSteal) {
      // Stolen callbacks may still be running when the new lock is granted.
      assert.strictEqual(
        Array.from(counters.subarray(0, resourceCount)).reduce((a, b) => a + b, 0),
        workerCount * rounds,
      );
    } else {
      assert.deepStrictEqual(Array.from(counters.subarray(resourceCount)), [0, 0, 0, 0]);
    }
  }

  it('grants exclusive locks atomically across workers', async (t) => {
    await checkExclusiveGrants(t, false);
  });

  it('grants exclusive locks atomically alongside steals', async (t) => {
    await checkExclusiveGrants(t, true);
  });
});
