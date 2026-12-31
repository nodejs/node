'use strict';
require('../common');
const assert = require('assert');
const { beforeEach, describe, it, mock } = require('node:test');
const nodeTimers = require('timers');
const MockTracker = mock.constructor;

describe('mocks of the same property', () => {
  let tracker;
  let object;

  beforeEach(() => {
    tracker = new MockTracker();
    let value = 'real';
    object = {
      method() { return 'real'; },
      property: 'real',
      get accessor() { return value; },
      set accessor(v) { value = v; },
    };
  });

  for (const restore of ['reset', 'restoreAll']) {
    it(`${restore}() restores a method that was mocked more than once`, () => {
      const { method } = object;
      for (const value of ['A', 'B', 'C']) {
        tracker.method(object, 'method', () => value);
      }
      assert.strictEqual(object.method(), 'C');
      tracker[restore]();
      assert.strictEqual(object.method, method);
    });

    it(`${restore}() restores a property that was mocked more than once`, () => {
      const descriptor = Object.getOwnPropertyDescriptor(object, 'property');
      tracker.property(object, 'property', 'A');
      tracker.property(object, 'property', 'B');
      assert.strictEqual(object.property, 'B');
      tracker[restore]();
      assert.deepStrictEqual(Object.getOwnPropertyDescriptor(object, 'property'), descriptor);
    });

    it(`${restore}() restores a mocked getter and setter`, () => {
      const descriptor = Object.getOwnPropertyDescriptor(object, 'accessor');
      tracker.getter(object, 'accessor', () => 'A');
      tracker.setter(object, 'accessor', () => {});
      tracker[restore]();
      assert.deepStrictEqual(Object.getOwnPropertyDescriptor(object, 'accessor'), descriptor);
    });
  }

  it('can be restored oldest first', () => {
    const { method } = object;
    const a = tracker.method(object, 'method', () => 'A');
    const b = tracker.method(object, 'method', () => 'B');
    a.mock.restore();
    assert.strictEqual(object.method(), 'B');
    b.mock.restore();
    assert.strictEqual(object.method, method);
  });

  it('can restore a getter without its setter', () => {
    const getter = tracker.getter(object, 'accessor', () => 'A');
    const setter = tracker.setter(object, 'accessor', () => {});
    getter.mock.restore();
    object.accessor = 'ignored';
    assert.strictEqual(setter.mock.callCount(), 1);
    assert.strictEqual(object.accessor, 'real');
  });

  it('keep the newest mock when an older one runs out of calls', () => {
    const a = tracker.method(object, 'method', () => 'A', { times: 1 });
    tracker.method(object, 'method', () => 'B');
    assert.strictEqual(a(), 'A');
    assert.strictEqual(object.method(), 'B');
    tracker.reset();
    assert.strictEqual(object.method(), 'real');
  });

  it('can belong to different trackers', () => {
    const other = new MockTracker();
    tracker.method(object, 'method', () => 'A');
    other.method(object, 'method', () => 'B');
    tracker.reset();
    assert.strictEqual(object.method(), 'B');
    other.reset();
    assert.strictEqual(object.method(), 'real');
  });

  it('can be restored after mocking an accessor with a value', () => {
    const descriptor = Object.getOwnPropertyDescriptor(object, 'accessor');
    tracker.property(object, 'accessor', 'A');
    assert.strictEqual(object.accessor, 'A');
    tracker.reset();
    assert.deepStrictEqual(Object.getOwnPropertyDescriptor(object, 'accessor'), descriptor);
  });

  it('can replace inherited methods and accessors', () => {
    for (const proto of [object, Object.freeze({ __proto__: null, ...object, get accessor() { return 'real'; } })]) {
      const child = { __proto__: proto };
      const a = tracker.method(child, 'method', () => 'A');
      const b = tracker.method(child, 'method', () => 'B');
      tracker.getter(child, 'accessor', () => 'A');
      a.mock.restore();
      assert.strictEqual(child.method(), 'B');
      b.mock.restore();
      assert.strictEqual(child.method, proto.method);
      tracker.reset();
      assert.strictEqual(child.accessor, 'real');
    }
  });
});

describe('mocks combined with mock timers', () => {
  const mockMethod = (tracker) => {
    tracker.method(globalThis, 'setTimeout', () => 'A');
    tracker.method(nodeTimers, 'setTimeout', () => 'A');
  };
  const enableTimers = (tracker) => tracker.timers.enable({ apis: ['setTimeout'] });

  for (const [name, steps] of [
    ['before', [mockMethod, enableTimers]],
    ['after', [enableTimers, mockMethod]],
  ]) {
    it(`restores timers mocked ${name} enabling mock timers`, () => {
      const globals = Object.getOwnPropertyDescriptor(globalThis, 'setTimeout');
      const timers = Object.getOwnPropertyDescriptor(nodeTimers, 'setTimeout');
      const tracker = new MockTracker();
      for (const step of steps) step(tracker);
      tracker.reset();
      assert.deepStrictEqual(Object.getOwnPropertyDescriptor(globalThis, 'setTimeout'), globals);
      assert.deepStrictEqual(Object.getOwnPropertyDescriptor(nodeTimers, 'setTimeout'), timers);
    });
  }

  it('restores every mocked API', () => {
    const targets = [
      [globalThis, ['setTimeout', 'clearTimeout', 'setInterval', 'clearInterval',
                    'setImmediate', 'clearImmediate', 'Date']],
      [nodeTimers, ['setTimeout', 'clearTimeout', 'setInterval', 'clearInterval',
                    'setImmediate', 'clearImmediate']],
      [nodeTimers.promises, ['setTimeout', 'setInterval', 'setImmediate']],
      [nodeTimers.promises.scheduler, ['wait']],
      [AbortSignal, ['timeout']],
    ];
    const snapshot = () => targets.flatMap(([object, keys]) => {
      return keys.map((key) => Object.getOwnPropertyDescriptor(object, key));
    });
    const before = snapshot();
    const tracker = new MockTracker();
    tracker.timers.enable();
    for (const [i, descriptor] of snapshot().entries()) {
      assert.notStrictEqual(descriptor.value, before[i]?.value);
    }
    tracker.reset();
    assert.deepStrictEqual(snapshot(), before);
  });
});
