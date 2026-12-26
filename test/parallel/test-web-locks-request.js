'use strict';

const common = require('../common');

// Tests how navigator.locks.request() calls the callback and settles.

const assert = require('node:assert');
const { AsyncLocalStorage } = require('node:async_hooks');
const { test } = require('node:test');

const { locks } = navigator;

test('rejects with the reason of the signal, even if it is falsy', async () => {
  await locks.request('reason', common.mustCall(async () => {
    for (const reason of [0, null, '', false, NaN, 'reason']) {
      const controller = new AbortController();
      const { signal } = controller;
      const request = locks.request('reason', { signal }, common.mustNotCall());
      controller.abort(reason);
      const expected = { status: 'rejected', reason };
      assert.deepStrictEqual(await Promise.allSettled([request]), [expected]);
      // The signal is aborted already.
      assert.deepStrictEqual(await Promise.allSettled([
        locks.request('reason', { signal }, common.mustNotCall()),
      ]), [expected]);
    }

    const controller = new AbortController();
    const request = locks.request('reason', { signal: controller.signal },
                                  common.mustNotCall());
    controller.abort();
    await assert.rejects(request, { name: 'AbortError' });
  }));
});

test('checks the options before the signal', async () => {
  const signal = AbortSignal.abort();
  const callback = common.mustNotCall();
  for (const [name, options] of [
    ['-name', {}],
    ['name', { steal: true }],
    ['name', { ifAvailable: true }],
    ['name', { steal: true, mode: 'shared' }],
  ]) {
    await assert.rejects(locks.request(name, { ...options, signal }, callback),
                         { name: 'NotSupportedError' });
  }
  await assert.rejects(locks.request('name', { signal }, callback),
                       { name: 'AbortError' });
});

test('does not replace an error of the callback', async () => {
  const error = new Error('LOCK_STOLEN');
  await assert.rejects(locks.request('error', () => { throw error; }), error);
  await assert.rejects(locks.request('error', async () => { throw error; }), error);

  const stolen = assert.rejects(
    locks.request('error', () => new Promise(() => {})), { name: 'AbortError' });
  await locks.request('error', { steal: true }, common.mustCall());
  await stolen;
});

// The callback is called in the same way with and without a signal.
for (const withSignal of [false, true]) {
  const options = withSignal ? { signal: new AbortController().signal } : {};
  const suffix = withSignal ? 'with a signal' : 'without a signal';

  test(`calls the callback after request() returns, ${suffix}`, async () => {
    let returned = false;
    const request = locks.request('async', options, common.mustCall(() => {
      assert.strictEqual(returned, true);
    }));
    returned = true;
    await request;
  });

  test(`holds the lock until a thenable is settled, ${suffix}`, async () => {
    for (const outcome of ['resolve', 'reject']) {
      let active = false;
      const thenable = {
        then(resolve, reject) {
          setTimeout(() => {
            active = false;
            (outcome === 'resolve' ? resolve : reject)('value');
          }, common.platformTimeout(20));
        },
      };
      const results = Promise.allSettled([
        locks.request('thenable', options, common.mustCall(() => {
          active = true;
          return thenable;
        })),
        locks.request('thenable', options, common.mustCall(() => active)),
      ]);
      assert.deepStrictEqual(await results, [
        outcome === 'resolve' ?
          { status: 'fulfilled', value: 'value' } :
          { status: 'rejected', reason: 'value' },
        { status: 'fulfilled', value: false },
      ]);
    }
  });

  test(`calls the callback in the context of the request, ${suffix}`, async () => {
    const storage = new AsyncLocalStorage();
    const { promise: gate, resolve: release } = Promise.withResolvers();
    const getStore = common.mustCall(() => storage.getStore(), 2);
    const requests = [
      storage.run('holder', () => locks.request('context', options, () => gate)),
      storage.run('first', () => locks.request('context', options, getStore)),
      storage.run('second', () => locks.request('context', options, async () => getStore())),
    ];
    storage.run('releaser', release);
    assert.deepStrictEqual(await Promise.all(requests), [undefined, 'first', 'second']);
  });
}

test('rejects if the signal is aborted just before the callback', async () => {
  const controller = new AbortController();
  const request = locks.request('gap', { signal: controller.signal },
                                common.mustNotCall());
  // The lock is granted, but the callback is not called yet.
  controller.abort('reason');
  assert.deepStrictEqual(await Promise.allSettled([request]),
                         [{ status: 'rejected', reason: 'reason' }]);
  await locks.request('gap', common.mustCall());
});

test('ignores a signal that is aborted after the callback is called', async () => {
  const controller = new AbortController();
  const { signal } = controller;
  assert.strictEqual(await locks.request('late', { signal }, async () => {
    controller.abort();
    await new Promise(setImmediate);
    return 'value';
  }), 'value');
});
