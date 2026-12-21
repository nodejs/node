'use strict';
const { describe, it, test } = require('node:test');
const { log } = require('./log.js');

// Keeps the event loop alive until the test's signal aborts.
function hang(signal) {
  if (signal.aborted) return Promise.resolve();
  return new Promise((resolve) => {
    const interval = setInterval(() => {}, 1000);
    signal.addEventListener('abort', () => {
      clearInterval(interval);
      resolve();
    });
  });
}

test('pre-aborted', { repeat: 3, signal: AbortSignal.abort() }, () => log('pre-aborted'));

let timeouts = 0;
test('one execution times out', { repeat: 3, timeout: 100 }, async (t) => {
  log('timeout-body');
  if (++timeouts === 1) {
    await hang(t.signal);
  }
});

describe('parent timeout', { concurrency: 1, timeout: 200 }, () => {
  it('hangs', { repeat: 3 }, async (t) => {
    log('hangs');
    await hang(t.signal);
  });
});

test('abort during execution', { repeat: 3 }, async (t) => {
  const controller = new AbortController();
  await t.test('child', { repeat: 2, signal: controller.signal }, async (ct) => {
    log('abort-child');
    controller.abort();
    await hang(ct.signal);
  });
});
