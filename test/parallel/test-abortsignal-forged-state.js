'use strict';

// Node.js internals must read the state of a genuine AbortSignal directly,
// not through the public `aborted` and `reason` getters, which user code can
// replace.

const common = require('../common');
const assert = require('assert');
const { once, EventEmitter } = require('events');
const { setTimeout: sleep } = require('timers/promises');

function forge(signal) {
  Object.defineProperty(signal, 'aborted', {
    get: common.mustNotCall('aborted getter'),
  });
  Object.defineProperty(signal, 'reason', {
    get: common.mustNotCall('reason getter'),
  });
  return signal;
}

(async () => {
  // An aborted signal whose getters were replaced on the instance.
  {
    const reason = new Error('real reason');
    const signal = forge(AbortSignal.abort(reason));
    await assert.rejects(sleep(10, null, { signal }), {
      name: 'AbortError',
      cause: reason,
    });
    await assert.rejects(once(new EventEmitter(), 'foo', { signal }), {
      name: 'AbortError',
      cause: reason,
    });
  }

  // A signal that is not aborted.
  {
    const signal = forge(new AbortController().signal);
    assert.strictEqual(await sleep(1, 'ok', { signal }), 'ok');
  }

  // Getters replaced on AbortSignal.prototype.
  {
    const desc = Object.getOwnPropertyDescriptors(AbortSignal.prototype);
    Object.defineProperties(AbortSignal.prototype, {
      aborted: { get: common.mustNotCall('aborted getter') },
      reason: { get: common.mustNotCall('reason getter') },
    });
    const reason = new Error('real reason');
    await assert.rejects(sleep(10, null, { signal: AbortSignal.abort(reason) }), {
      name: 'AbortError',
      cause: reason,
    });
    Object.defineProperties(AbortSignal.prototype, {
      aborted: desc.aborted,
      reason: desc.reason,
    });
  }

  // Objects that only look like AbortSignals still use the public properties.
  {
    const reason = new Error('duck reason');
    const signal = {
      aborted: true,
      reason,
      addEventListener() {},
      removeEventListener() {},
    };
    await assert.rejects(once(new EventEmitter(), 'foo', { signal }), {
      name: 'AbortError',
      cause: reason,
    });
  }

  // Internal code uses neither the public AbortController API, nor the
  // public throwIfAborted() method, of the controllers and signals it uses.
  {
    const { pipeline } = require('stream/promises');
    const { Readable, Writable } = require('stream');
    const desc = {
      signal: Object.getOwnPropertyDescriptor(AbortController.prototype, 'signal'),
      abort: Object.getOwnPropertyDescriptor(AbortController.prototype, 'abort'),
      throwIfAborted: Object.getOwnPropertyDescriptor(AbortSignal.prototype, 'throwIfAborted'),
    };
    Object.defineProperties(AbortController.prototype, {
      signal: { get: common.mustNotCall('signal getter') },
      abort: { value: common.mustNotCall('abort()') },
    });
    Object.defineProperty(AbortSignal.prototype, 'throwIfAborted', {
      value: common.mustNotCall('throwIfAborted()'),
    });
    try {
      await pipeline(Readable.from([1, 2, 3]),
                     new Writable({ objectMode: true, write(c, e, cb) { cb(); } }));
      const reason = new Error('real reason');
      await assert.rejects(
        navigator.locks.request('forged', { signal: AbortSignal.abort(reason) },
                                common.mustNotCall()),
        reason);
    } finally {
      Object.defineProperties(AbortController.prototype, {
        signal: desc.signal,
        abort: desc.abort,
      });
      Object.defineProperty(AbortSignal.prototype, 'throwIfAborted', desc.throwIfAborted);
    }
  }

  // The state of an AbortSignal is not reachable through a Proxy.
  {
    const proxy = new Proxy(AbortSignal.abort(), {});
    assert.throws(() => proxy.aborted, { code: 'ERR_INVALID_THIS' });
    assert.throws(() => proxy.reason, { code: 'ERR_INVALID_THIS' });
  }
})().then(common.mustCall());
