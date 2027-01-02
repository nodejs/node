// Flags: --expose-internals --expose-gc
'use strict';

// Long lists of listeners are indexed by listener. Check that adding, removing
// and dispatching work the same as for short ones.

const common = require('../common');
const assert = require('assert');
const { kWeakHandler, NodeEventTarget } = require('internal/event_target');

const count = 200;

function setup(target = new EventTarget()) {
  const calls = [];
  const listeners = [];
  for (let i = 0; i < count; i++) {
    listeners.push(() => calls.push(i));
    target.addEventListener('foo', listeners[i]);
  }
  const dispatch = () => {
    calls.length = 0;
    target.dispatchEvent(new Event('foo'));
    return calls.slice();
  };
  return { target, calls, listeners, dispatch };
}

const all = Array.from({ length: count }, (_, i) => i);

{
  // Duplicates are ignored, and removed listeners can be added again at the end.
  const { target, listeners, dispatch } = setup();
  for (const listener of listeners)
    target.addEventListener('foo', listener);
  assert.deepStrictEqual(dispatch(), all);

  // The first, a middle, and the last one.
  for (const i of [0, 100, count - 1]) {
    target.removeEventListener('foo', listeners[i]);
    target.removeEventListener('foo', listeners[i]);
    const rest = all.filter((j) => j !== i);
    assert.deepStrictEqual(dispatch(), rest);
    target.addEventListener('foo', listeners[i]);
    assert.deepStrictEqual(dispatch(), [...rest, i]);
    // Restore the order.
    for (const listener of listeners)
      target.removeEventListener('foo', listener);
    assert.deepStrictEqual(dispatch(), []);
    for (const listener of listeners)
      target.addEventListener('foo', listener);
  }
}

{
  // The same listener can be added once per capture phase, in either order,
  // before and after the list is long.
  for (const first of [true, false]) {
    const target = new EventTarget();
    const early = common.mustCall(2);
    const late = common.mustCall(2);
    target.addEventListener('foo', early, first);
    target.addEventListener('foo', early, !first);
    for (let i = 0; i < count; i++)
      target.addEventListener('foo', () => {});
    target.addEventListener('foo', late, first);
    target.addEventListener('foo', late, !first);
    target.addEventListener('foo', late, first);
    target.dispatchEvent(new Event('foo'));

    for (const capture of [true, false]) {
      target.removeEventListener('foo', early, capture);
      target.removeEventListener('foo', late, capture);
    }
    target.dispatchEvent(new Event('foo'));
  }
}

{
  // Listeners with handleEvent(), and listeners removed by `once` or a signal.
  const { target, listeners, dispatch } = setup();
  const object = { handleEvent: common.mustCall() };
  target.addEventListener('foo', object);
  target.addEventListener('foo', object);
  assert.deepStrictEqual(dispatch(), all);
  target.removeEventListener('foo', object);

  const once = common.mustCall(2);
  target.addEventListener('foo', once, { once: true });
  dispatch();
  dispatch();
  target.addEventListener('foo', once, { once: true });
  dispatch();

  const controller = new AbortController();
  const aborted = common.mustNotCall();
  target.addEventListener('foo', aborted, { signal: controller.signal });
  controller.abort();
  assert.deepStrictEqual(dispatch(), all);

  // Shrinks back to a short list.
  for (let i = 3; i < count; i++)
    target.removeEventListener('foo', listeners[i]);
  target.addEventListener('foo', listeners[1]);
  assert.deepStrictEqual(dispatch(), [0, 1, 2]);
}

{
  // Listeners added and removed while dispatching.
  const { target, listeners, dispatch } = setup();
  const added = common.mustCall();
  const mutate = common.mustCall(() => {
    target.removeEventListener('foo', mutate);
    target.removeEventListener('foo', listeners[count - 1]);
    target.addEventListener('foo', added);
  });
  target.removeEventListener('foo', listeners[0]);
  target.addEventListener('foo', mutate);
  target.addEventListener('foo', listeners[0]);
  // The last listener was already called when it's removed.
  assert.deepStrictEqual(dispatch(), [...all.slice(1), 0]);
  target.removeEventListener('foo', added);
  assert.deepStrictEqual(dispatch(), [...all.slice(1, -1), 0]);
}

{
  // An index doesn't keep weak listeners alive, and they are still found.
  const { target, dispatch } = setup();
  target.addEventListener('foo', () => {});
  const weak = common.mustCall();
  target.addEventListener('foo', weak, { [kWeakHandler]: {} });
  target.addEventListener('foo', weak);
  assert.deepStrictEqual(dispatch(), all);
  target.removeEventListener('foo', weak);
  assert.deepStrictEqual(dispatch(), all);

  let collected = false;
  const registry = new FinalizationRegistry(() => { collected = true; });
  (() => {
    const listener = () => {};
    registry.register(listener);
    target.addEventListener('foo', listener, { [kWeakHandler]: {} });
  })();
  (async () => {
    for (let i = 0; i < 20 && !collected; i++) {
      await new Promise(setImmediate);
      globalThis.gc();
    }
    assert.ok(collected);
    assert.deepStrictEqual(dispatch(), all);
  })().then(common.mustCall());
}

{
  // removeAllListeners() starts over with an empty list.
  const { target, listeners, dispatch } = setup(new NodeEventTarget());
  target.removeAllListeners('foo');
  assert.strictEqual(target.listenerCount('foo'), 0);
  target.addEventListener('foo', listeners[5]);
  target.addEventListener('foo', listeners[5]);
  assert.strictEqual(target.listenerCount('foo'), 1);
  assert.deepStrictEqual(dispatch(), [5]);
}
