'use strict';

const common = require('../common');

// Tests how navigator.locks.request() calls the callback and settles.

const assert = require('node:assert');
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
