// Flags: --expose-gc
'use strict';

// Node.js APIs accept objects that implement AbortSignal without being
// AbortSignals, like AbortSignal polyfills, and follow them through their
// public API.

const common = require('../common');
const assert = require('assert');
const events = require('events');
const stream = require('stream');
const util = require('util');
const { setTimeout: sleep } = require('timers/promises');

class PolyfillSignal {
  #listeners = [];
  aborted = false;
  reason = undefined;

  addEventListener(type, listener, options) {
    if (type !== 'abort' || this.#listeners.some((l) => l.listener === listener)) return;
    this.#listeners.push({ listener, once: Boolean(options?.once) });
  }

  removeEventListener(type, listener) {
    const index = this.#listeners.findIndex((l) => l.listener === listener);
    if (index !== -1) this.#listeners.splice(index, 1);
  }

  get listenerCount() {
    return this.#listeners.length;
  }

  abort(reason = new DOMException('This operation was aborted', 'AbortError')) {
    if (this.aborted) return;
    this.aborted = true;
    this.reason = reason;
    const event = { type: 'abort', target: this };
    for (const { listener, once } of [...this.#listeners]) {
      if (once) this.removeEventListener('abort', listener);
      listener.call(this, event);
    }
  }
}

// An older polyfill, which predates AbortSignal.prototype.throwIfAborted().
class PolyfillSignalWithoutThrowIfAborted extends PolyfillSignal {}
PolyfillSignal.prototype.throwIfAborted = function() {
  if (this.aborted) throw this.reason;
};
Object.defineProperty(PolyfillSignalWithoutThrowIfAborted.prototype, 'throwIfAborted', {
  value: undefined,
});

async function collectGarbageUntil(condition) {
  for (let i = 0; i < 20 && !condition(); i++) {
    globalThis.gc();
    await sleep(10);
  }
}

(async () => {
  // A sample of APIs.
  {
    const signal = new PolyfillSignal();
    const promise = sleep(common.platformTimeout(10000), null, { signal });
    signal.abort();
    await assert.rejects(promise, { name: 'AbortError' });
    assert.strictEqual(signal.listenerCount, 0);
  }
  {
    const signal = new PolyfillSignal();
    const ee = new events.EventEmitter();
    const promise = events.once(ee, 'foo', { signal });
    ee.emit('foo');
    await promise;
    assert.strictEqual(signal.listenerCount, 0);
  }
  {
    const signal = new PolyfillSignal();
    const target = new EventTarget();
    target.addEventListener('foo', common.mustNotCall(), { signal });
    signal.abort();
    target.dispatchEvent(new Event('foo'));
  }

  // Stream operators, which compose the signal with AbortSignal.any().
  {
    const signal = new PolyfillSignal();
    const promise = stream.Readable.from((async function*() {
      yield 1;
      await new Promise(() => {});
    })()).map((x) => x, { signal }).toArray();
    signal.abort();
    await assert.rejects(promise, { name: 'AbortError' });
  }

  // APIs checking for an aborted signal don't need throwIfAborted().
  for (const Signal of [PolyfillSignal, PolyfillSignalWithoutThrowIfAborted]) {
    const signal = new Signal();
    const reason = new Error('reason');
    signal.abort(reason);
    await assert.rejects(
      navigator.locks.request('polyfill', { signal }, common.mustNotCall()),
      reason);
  }

  // util.aborted().
  {
    const signal = new PolyfillSignal();
    const promise = util.aborted(signal, {});
    signal.abort();
    // It resolves with undefined, as with an AbortSignal, not with the event.
    assert.strictEqual(await promise, undefined);
    assert.strictEqual(signal.listenerCount, 0);
  }
  {
    // The listener is removed once the resource is collected.
    const signal = new PolyfillSignal();
    for (let i = 0; i < 10; i++) util.aborted(signal, {});
    assert.strictEqual(signal.listenerCount, 10);
    await collectGarbageUntil(() => signal.listenerCount === 0);
    assert.strictEqual(signal.listenerCount, 0);
  }

  // AbortSignal.any().
  {
    const signal = new PolyfillSignal();
    const controller = new AbortController();
    const composite = AbortSignal.any([controller.signal, signal]);
    assert.strictEqual(composite.aborted, false);
    composite.addEventListener('abort', common.mustCall());
    signal.abort('polyfill reason');
    assert.strictEqual(composite.aborted, true);
    assert.strictEqual(composite.reason, 'polyfill reason');
    assert.strictEqual(signal.listenerCount, 0);
  }
  {
    // Aborting through a genuine source stops following the polyfill.
    const signal = new PolyfillSignal();
    const controller = new AbortController();
    const composite = AbortSignal.any([signal, controller.signal]);
    assert.strictEqual(signal.listenerCount, 1);
    controller.abort('native reason');
    assert.strictEqual(composite.reason, 'native reason');
    assert.strictEqual(signal.listenerCount, 0);
  }
  {
    // An aborted polyfill aborts the result immediately, without a listener.
    const signal = new PolyfillSignal();
    signal.abort('reason');
    const composite = AbortSignal.any([signal]);
    assert.strictEqual(composite.aborted, true);
    assert.strictEqual(composite.reason, 'reason');
    assert.strictEqual(signal.listenerCount, 0);
  }
  {
    // A polyfill listed twice is followed once.
    const signal = new PolyfillSignal();
    AbortSignal.any([signal, signal]);
    assert.strictEqual(signal.listenerCount, 1);
  }
  {
    // Composites of composites follow the polyfill sources too.
    const signal = new PolyfillSignal();
    const inner = AbortSignal.any([signal]);
    const outer = AbortSignal.any([inner]);
    signal.abort('reason');
    assert.strictEqual(inner.reason, 'reason');
    assert.strictEqual(outer.reason, 'reason');
  }
  {
    // Collected composites stop following the polyfill.
    const signal = new PolyfillSignal();
    for (let i = 0; i < 100; i++) AbortSignal.any([signal]);
    assert.strictEqual(signal.listenerCount, 100);
    await collectGarbageUntil(() => signal.listenerCount === 0);
    assert.strictEqual(signal.listenerCount, 0);
  }
  {
    // A composite with a listener is kept alive while the polyfill can abort.
    const signal = new PolyfillSignal();
    let fired = false;
    AbortSignal.any([signal]).addEventListener('abort', () => { fired = true; });
    for (let i = 0; i < 5; i++) {
      globalThis.gc();
      await sleep(10);
    }
    signal.abort();
    assert.ok(fired);
  }
  {
    // Objects that don't implement the listener methods are still rejected.
    for (const value of [{}, { aborted: false }, { aborted: false, addEventListener() {} }]) {
      assert.throws(() => AbortSignal.any([value]), { code: 'ERR_INVALID_ARG_TYPE' });
      await assert.rejects(util.aborted(value, {}), { code: 'ERR_INVALID_ARG_TYPE' });
    }
  }
})().then(common.mustCall());
