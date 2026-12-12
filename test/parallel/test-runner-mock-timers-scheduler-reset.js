'use strict';

require('../common');
const assert = require('node:assert/strict');
const { test } = require('node:test');
const { scheduler } = require('node:timers/promises');

const originalWait = scheduler.wait;

for (const options of [undefined, { apis: ['scheduler.wait'] }]) {
  test(`mock timers reset restores scheduler.wait with ${options ? 'explicit' : 'default'} APIs`, async (t) => {
    try {
      t.mock.timers.enable(options);
      const pending = scheduler.wait(100);
      t.mock.timers.tick(100);
      await pending;
      t.mock.timers.reset();

      await scheduler.wait(1);
      assert.strictEqual(scheduler.wait, originalWait);
      assert.strictEqual(Object.hasOwn(scheduler, 'wait'), false);
    } finally {
      t.mock.timers.reset();
      delete scheduler.wait;
    }
  });
}

test('mock timers reset preserves an existing own scheduler.wait descriptor', async (t) => {
  function customWait(delay) {
    return originalWait.call(this, delay);
  }
  const descriptor = { value: customWait, writable: true, enumerable: false, configurable: true };
  Object.defineProperty(scheduler, 'wait', descriptor);
  try {
    t.mock.timers.enable({ apis: ['scheduler.wait'] });
    t.mock.timers.reset();

    await scheduler.wait(1);
    assert.deepStrictEqual(Object.getOwnPropertyDescriptor(scheduler, 'wait'), descriptor);
  } finally {
    t.mock.timers.reset();
    delete scheduler.wait;
  }
});

test('mock timer teardown restores scheduler.wait after a test finishes', async (t) => {
  try {
    await t.test('mock scheduler.wait', (t) => {
      t.mock.timers.enable({ apis: ['scheduler.wait'] });
    });
    await scheduler.wait(1);
    assert.strictEqual(scheduler.wait, originalWait);
  } finally {
    delete scheduler.wait;
  }
});
