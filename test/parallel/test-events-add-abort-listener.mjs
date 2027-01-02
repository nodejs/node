import * as common from '../common/index.mjs';
import * as events from 'node:events';
import * as assert from 'node:assert';
import { describe, it } from 'node:test';

describe('events.addAbortListener', () => {
  it('should throw if signal not provided', () => {
    assert.throws(() => events.addAbortListener(), { code: 'ERR_INVALID_ARG_TYPE' });
  });

  it('should throw if provided signal is invalid', () => {
    assert.throws(() => events.addAbortListener(undefined), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => events.addAbortListener(null), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => events.addAbortListener({}), { code: 'ERR_INVALID_ARG_TYPE' });
  });

  it('should throw if listener is not a function', () => {
    const { signal } = new AbortController();
    assert.throws(() => events.addAbortListener(signal), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => events.addAbortListener(signal, {}), { code: 'ERR_INVALID_ARG_TYPE' });
    assert.throws(() => events.addAbortListener(signal, undefined), { code: 'ERR_INVALID_ARG_TYPE' });
  });

  it('should return a Disposable', () => {
    const { signal } = new AbortController();
    const disposable = events.addAbortListener(signal, common.mustNotCall());

    assert.strictEqual(typeof disposable[Symbol.dispose], 'function');
  });

  it('should execute the listener immediately for aborted runners', () => {
    const disposable = events.addAbortListener(AbortSignal.abort(), common.mustCall());
    assert.strictEqual(typeof disposable[Symbol.dispose], 'function');
  });

  it('should pass an abort event to the listener for aborted runners', async () => {
    const signal = AbortSignal.abort();
    const { promise, resolve } = Promise.withResolvers();
    events.addAbortListener(signal, (e) => resolve([e, e?.currentTarget]));

    const [event, currentTarget] = await promise;
    assert.strictEqual(event.type, 'abort');
    assert.strictEqual(event.target, signal);
    assert.strictEqual(event.isTrusted, true);
    assert.strictEqual(currentTarget, signal);
  });

  it('should not execute the listener for aborted runners when disposed', async () => {
    const disposable = events.addAbortListener(AbortSignal.abort(), common.mustNotCall());
    disposable[Symbol.dispose]();

    await new Promise(setImmediate);
  });

  it('should execute the listener even when event propagation stopped', () => {
    const controller = new AbortController();
    const { signal } = controller;

    signal.addEventListener('abort', (e) => e.stopImmediatePropagation());
    events.addAbortListener(
      signal,
      common.mustCall((e) => assert.strictEqual(e.target, signal)),
    );

    controller.abort();
  });

  it('should remove event listeners when disposed', () => {
    const controller = new AbortController();
    const disposable = events.addAbortListener(controller.signal, common.mustNotCall());
    disposable[Symbol.dispose]();
    controller.abort();
  });

  it('should invoke the listener with consistent thisArg binding', async () => {
    const abortedLater = new AbortController();
    let thisArgForLater;
    events.addAbortListener(abortedLater.signal, common.mustCall(function() {
      thisArgForLater = this;
    }));
    abortedLater.abort();

    const abortedNow = AbortSignal.abort();
    let thisArgForNow;
    events.addAbortListener(abortedNow, common.mustCall(function() {
      thisArgForNow = this ?? 'should be the signal';
    }));

    await new Promise(setImmediate);

    assert.strictEqual(thisArgForLater, abortedLater.signal);
    assert.strictEqual(thisArgForNow, abortedNow);
  });
});
