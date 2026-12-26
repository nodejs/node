'use strict';

const common = require('../common');
const assert = require('assert');
const { AsyncLocalStorage, createHook, executionAsyncId } = require('async_hooks');

const asyncLocalStorage = new AsyncLocalStorage();
const runInAsyncScope =
  asyncLocalStorage.run(123, common.mustCall(() => AsyncLocalStorage.snapshot()));
const result =
  asyncLocalStorage.run(321, common.mustCall(() => {
    return runInAsyncScope(() => {
      return asyncLocalStorage.getStore();
    });
  }));
assert.strictEqual(result, 123);

{
  // Call the function with an undefined receiver and forward its arguments.
  const snapshot = AsyncLocalStorage.snapshot();
  assert.strictEqual(snapshot.length, 1);
  assert.deepStrictEqual(snapshot(function(...args) {
    return [this, args];
  }, 1, 2, 3), [undefined, [1, 2, 3]]);
  assert.throws(() => snapshot(null), TypeError);
}

{
  // The caller's context is restored, whatever the function does.
  const other = new AsyncLocalStorage();
  const snapshot = asyncLocalStorage.run('captured', AsyncLocalStorage.snapshot);
  asyncLocalStorage.run('caller', common.mustCall(() => {
    other.run('other', common.mustCall(() => {
      snapshot(common.mustCall(() => {
        assert.strictEqual(asyncLocalStorage.getStore(), 'captured');
        assert.strictEqual(other.getStore(), undefined);
        asyncLocalStorage.enterWith('changed');
        other.enterWith('changed');
      }));
      assert.strictEqual(asyncLocalStorage.getStore(), 'caller');
      assert.strictEqual(other.getStore(), 'other');

      assert.throws(() => snapshot(common.mustCall(() => {
        assert.strictEqual(asyncLocalStorage.getStore(), 'captured');
        throw new Error('boom');
      })), /boom/);
      assert.strictEqual(asyncLocalStorage.getStore(), 'caller');
      assert.strictEqual(other.getStore(), 'other');
    }));
  }));
}

{
  // A snapshot taken without a context clears the caller's, and async work
  // started in a snapshot inherits it.
  const empty = AsyncLocalStorage.snapshot();
  const snapshot = asyncLocalStorage.run('captured', AsyncLocalStorage.snapshot);
  asyncLocalStorage.run('caller', common.mustCall(() => {
    assert.strictEqual(empty(() => asyncLocalStorage.getStore()), undefined);
    snapshot(common.mustCall(() => {
      setImmediate(common.mustCall(() => {
        assert.strictEqual(asyncLocalStorage.getStore(), 'captured');
      }));
      Promise.resolve().then(common.mustCall(() => {
        assert.strictEqual(asyncLocalStorage.getStore(), 'captured');
      }));
    }));
  }));
}

if (!process.env.NODE_TEST_WITH_ASYNC_HOOKS) {
  // Enabling a hook later must not change the snapshot's execution resource.
  const snapshot = asyncLocalStorage.run('captured', AsyncLocalStorage.snapshot);
  const caller = executionAsyncId();
  const read = () => [executionAsyncId(), asyncLocalStorage.getStore()];
  assert.deepStrictEqual(snapshot(read), [caller, 'captured']);

  const events = [];
  const hook = createHook({
    init(id) { events.push(id); },
    before(id) { events.push(id); },
    after(id) { events.push(id); },
  }).enable();
  try {
    assert.deepStrictEqual(snapshot(read), [caller, 'captured']);
    assert.deepStrictEqual(events, []);
  } finally {
    hook.disable();
  }
}

{
  // Hooks must see the snapshot's own resource when it runs.
  const events = [];
  const hook = createHook({
    init(id, type, trigger) { events.push(['init', id, trigger]); },
    before(id) { events.push(['before', id]); },
    after(id) { events.push(['after', id]); },
  }).enable();
  try {
    const caller = executionAsyncId();
    const snapshot = AsyncLocalStorage.snapshot();
    const id = snapshot(executionAsyncId);
    assert.deepStrictEqual(events, [
      ['init', id, caller],
      ['before', id],
      ['after', id],
    ]);
  } finally {
    hook.disable();
  }
}
