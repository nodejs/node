// Flags: --expose-gc --expose-internals
'use strict';

// Node.js internals react to an AbortSignal aborting through abort algorithms
// (https://dom.spec.whatwg.org/#abortsignal-abort-algorithms) rather than
// 'abort' event listeners: they are not observable as listeners, they run
// before any 'abort' event listener, user code can't prevent them, and they
// don't go through the public addEventListener()/removeEventListener().

const common = require('../common');
const assert = require('assert');
const { once, getEventListeners, EventEmitter } = require('events');
const { setTimeout: sleep } = require('timers/promises');
const { kRemoveListener } = require('internal/event_target');
const { addAbortAlgorithm } = require('internal/abort_controller');

(async () => {
  // Internal reactions are not 'abort' event listeners.
  {
    const ac = new AbortController();
    const promise = sleep(common.platformTimeout(1000), null, { signal: ac.signal });
    assert.strictEqual(getEventListeners(ac.signal, 'abort').length, 0);
    ac.abort();
    await assert.rejects(promise, { name: 'AbortError' });
  }

  // stopImmediatePropagation() in an 'abort' listener can't prevent them.
  {
    const ac = new AbortController();
    ac.signal.addEventListener('abort', common.mustCall((event) => {
      event.stopImmediatePropagation();
    }));
    const promise = sleep(common.platformTimeout(1000), null, { signal: ac.signal });
    ac.abort();
    await assert.rejects(promise, { name: 'AbortError' });
  }

  // They run before 'abort' event listeners, even ones added earlier. Here,
  // the listener added with { signal } is removed before the 'abort' listener
  // dispatches the event it would otherwise receive.
  {
    const ac = new AbortController();
    const target = new EventTarget();
    ac.signal.addEventListener('abort', common.mustCall(() => {
      target.dispatchEvent(new Event('foo'));
    }));
    target.addEventListener('foo', common.mustNotCall(), { signal: ac.signal });
    ac.abort();
  }

  // The public addEventListener() and removeEventListener() methods are not
  // used, whether replaced on AbortSignal.prototype or EventTarget.prototype.
  {
    const saved = {
      signalAdd: Object.getOwnPropertyDescriptor(AbortSignal.prototype, 'addEventListener'),
      signalRemove: Object.getOwnPropertyDescriptor(AbortSignal.prototype, 'removeEventListener'),
      targetAdd: EventTarget.prototype.addEventListener,
      targetRemove: EventTarget.prototype.removeEventListener,
    };
    AbortSignal.prototype.addEventListener = common.mustNotCall('addEventListener');
    AbortSignal.prototype.removeEventListener = common.mustNotCall('removeEventListener');
    EventTarget.prototype.addEventListener = common.mustNotCall('addEventListener');
    EventTarget.prototype.removeEventListener = common.mustNotCall('removeEventListener');
    try {
      const ac = new AbortController();
      assert.strictEqual(await sleep(1, 'ok', { signal: ac.signal }), 'ok');

      const ee = new EventEmitter();
      process.nextTick(() => ee.emit('foo', 42));
      assert.deepStrictEqual(await once(ee, 'foo', { signal: ac.signal }), [42]);

      const promise = sleep(common.platformTimeout(1000), null, { signal: ac.signal });
      ac.abort();
      await assert.rejects(promise, { name: 'AbortError' });
    } finally {
      if (saved.signalAdd === undefined) {
        delete AbortSignal.prototype.addEventListener;
      } else {
        Object.defineProperty(AbortSignal.prototype, 'addEventListener', saved.signalAdd);
      }
      if (saved.signalRemove === undefined) {
        delete AbortSignal.prototype.removeEventListener;
      } else {
        Object.defineProperty(AbortSignal.prototype, 'removeEventListener', saved.signalRemove);
      }
      EventTarget.prototype.addEventListener = saved.targetAdd;
      EventTarget.prototype.removeEventListener = saved.targetRemove;
    }
  }

  // A timeout signal with a pending abort algorithm is not garbage collected
  // before it fires, like one with a pending 'abort' listener, even when
  // nothing else references it.
  {
    let fired = false;
    addAbortAlgorithm(AbortSignal.timeout(common.platformTimeout(50)),
                      common.mustCall(() => { fired = true; }));
    // The timeout's timer is unref'd, so keep the event loop alive with
    // sleeps until it would have fired, collecting garbage meanwhile.
    for (let i = 0; i < 40 && !fired; i++) {
      globalThis.gc();
      await sleep(common.platformTimeout(10));
    }
    assert.ok(fired);
  }

  // An abort algorithm that throws is reported as an uncaught exception, and
  // doesn't prevent the other algorithms or the 'abort' event.
  {
    const ac = new AbortController();
    const error = new Error('boom');
    process.once('uncaughtException', common.mustCall((err) => {
      assert.strictEqual(err, error);
    }));
    // The algorithm of the { signal } option throws when removing a listener
    // whose target's removal hook throws.
    const target = new EventTarget();
    target[kRemoveListener] = () => { throw error; };
    target.addEventListener('foo', () => {}, { signal: ac.signal });
    const promise = sleep(common.platformTimeout(1000), null, { signal: ac.signal });
    ac.signal.addEventListener('abort', common.mustCall());
    ac.abort();
    await assert.rejects(promise, { name: 'AbortError' });
  }
})().then(common.mustCall());
