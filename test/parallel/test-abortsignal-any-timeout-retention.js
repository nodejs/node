// Flags: --expose-gc
'use strict';

// AbortSignal.any() keeps its timeout sources alive for as long as the
// composite signal is alive, and no longer.

const common = require('../common');
const assert = require('assert');
const { setTimeout: sleep } = require('timers/promises');

async function collectGarbage() {
  for (let i = 0; i < 10; i++) {
    globalThis.gc();
    await sleep(10);
  }
}

function createComposites(delay, count, addAndRemoveListener = false) {
  const refs = [];
  for (let i = 0; i < count; i++) {
    const timeout = AbortSignal.timeout(delay);
    refs.push(new WeakRef(timeout));
    AbortSignal.any([timeout]);
    if (addAndRemoveListener) {
      const listener = () => {};
      timeout.addEventListener('abort', listener);
      timeout.removeEventListener('abort', listener);
    }
  }
  return refs;
}

class PolyfillSignal {
  #listeners = new Set();
  aborted = false;
  reason = undefined;
  addEventListener(type, listener) { this.#listeners.add(listener); }
  removeEventListener(type, listener) { this.#listeners.delete(listener); }
  abort(reason) {
    this.aborted = true;
    this.reason = reason;
    for (const listener of [...this.#listeners]) listener();
  }
}

(async () => {
  {
    // A timeout passed to AbortSignal.any() is collected along with the
    // composite, before it fires.
    const refs = createComposites(common.platformTimeout(3_600_000), 20);
    await collectGarbage();
    assert.strictEqual(refs.filter((ref) => ref.deref() !== undefined).length, 0);
  }

  {
    // Nor is it kept alive by the composite after its last 'abort' listener
    // is removed.
    const refs = createComposites(common.platformTimeout(3_600_000), 20, true);
    await collectGarbage();
    assert.strictEqual(refs.filter((ref) => ref.deref() !== undefined).length, 0);
  }

  {
    // A timeout that already fired, passed to AbortSignal.any(), is collected.
    const signals = Array.from({ length: 20 }, () => AbortSignal.timeout(1));
    await sleep(common.platformTimeout(20));
    assert.ok(signals.every((signal) => signal.aborted));
    const refs = signals.map((signal) => {
      AbortSignal.any([signal]);
      return new WeakRef(signal);
    });
    signals.length = 0;
    await collectGarbage();
    assert.strictEqual(refs.filter((ref) => ref.deref() !== undefined).length, 0);
  }

  {
    // An unobserved composite signal still aborts when its timeout fires,
    // directly or through an inner composite signal.
    const composite = AbortSignal.any([AbortSignal.timeout(common.platformTimeout(50))]);
    const nested = AbortSignal.any([
      AbortSignal.any([AbortSignal.timeout(common.platformTimeout(50))]),
      new AbortController().signal,
    ]);
    await collectGarbage();
    await sleep(common.platformTimeout(100));
    assert.strictEqual(composite.reason?.name, 'TimeoutError');
    assert.strictEqual(nested.reason?.name, 'TimeoutError');
  }

  {
    // A composite signal aborting doesn't release a timeout source that
    // another observed composite signal follows.
    let fired = false;
    (() => {
      const timeout = AbortSignal.timeout(common.platformTimeout(100));
      AbortSignal.any([timeout]).addEventListener('abort', () => { fired = true; });
      const polyfill = new PolyfillSignal();
      AbortSignal.any([timeout, polyfill]).addEventListener('abort', common.mustCall());
      polyfill.abort('reason');
    })();
    await collectGarbage();
    await sleep(common.platformTimeout(150));
    assert.ok(fired);
  }

  {
    // Nor one that has its own 'abort' listener.
    let fired = false;
    (() => {
      const timeout = AbortSignal.timeout(common.platformTimeout(100));
      timeout.addEventListener('abort', () => { fired = true; });
      const polyfill = new PolyfillSignal();
      AbortSignal.any([timeout, polyfill]).addEventListener('abort', common.mustCall());
      polyfill.abort('reason');
    })();
    await collectGarbage();
    await sleep(common.platformTimeout(150));
    assert.ok(fired);
  }
})().then(common.mustCall());
