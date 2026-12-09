'use strict';

const common = require('../common');
const assert = require('assert');
const { AsyncResource, executionAsyncId } = require('async_hooks');

const fn = common.mustCall(AsyncResource.bind(() => {
  return executionAsyncId();
}));

setImmediate(common.mustCall(() => {
  const asyncId = executionAsyncId();
  assert.notStrictEqual(asyncId, fn());
}));

const asyncResource = new AsyncResource('test');

[1, false, '', {}, []].forEach((i) => {
  assert.throws(() => asyncResource.bind(i), {
    code: 'ERR_INVALID_ARG_TYPE'
  });
});

const fn2 = asyncResource.bind((a, b) => {
  return executionAsyncId();
});

assert.strictEqual(fn2.length, 2);

setImmediate(common.mustCall(() => {
  const asyncId = executionAsyncId();
  assert.strictEqual(asyncResource.asyncId(), fn2());
  assert.notStrictEqual(asyncId, fn2());
}));

const foo = {};
const fn3 = asyncResource.bind(common.mustCall(function() {
  assert.strictEqual(this, foo);
}), foo);
fn3();

const fn4 = asyncResource.bind(common.mustCall(function() {
  assert.strictEqual(this, undefined);
}));
fn4();

const fn5 = asyncResource.bind(common.mustCall(function() {
  assert.strictEqual(this, false);
}), false);
fn5();

const fn6 = asyncResource.bind(common.mustCall(function() {
  assert.strictEqual(this, 'test');
}));
fn6.call('test');

{
  const fns = [
    function() {
      return { asyncId: executionAsyncId(), self: this, args: [...arguments] };
    },
    function(a) {
      return { asyncId: executionAsyncId(), self: this, args: [...arguments] };
    },
    function(a, b) {
      return { asyncId: executionAsyncId(), self: this, args: [...arguments] };
    },
    function(a, b, c) {
      return { asyncId: executionAsyncId(), self: this, args: [...arguments] };
    },
    function(a, b, c, d) {
      return { asyncId: executionAsyncId(), self: this, args: [...arguments] };
    },
    function(a, b, c, d, e) {
      return { asyncId: executionAsyncId(), self: this, args: [...arguments] };
    },
  ];
  const receiver = { tag: 'receiver' };

  for (let i = 0; i < fns.length; i++) {
    for (const thisArg of [undefined, foo]) {
      const bound = asyncResource.bind(fns[i], thisArg);
      assert.strictEqual(bound.length, i);
      assert.deepStrictEqual(
        Object.getOwnPropertyDescriptor(bound, 'length'),
        { value: i, writable: false, enumerable: false, configurable: true },
      );
      assert.deepStrictEqual(
        Reflect.ownKeys(bound),
        thisArg === undefined ?
          ['length', 'name', 'prototype'] :
          ['length', 'name'],
      );
      assert.strictEqual(
        bound.name,
        thisArg === undefined ? 'bound' : 'bound runInAsyncScope',
      );

      const expectedSelf = thisArg === undefined ? receiver : foo;
      assert.deepStrictEqual(bound.call(receiver), {
        asyncId: asyncResource.asyncId(),
        self: expectedSelf,
        args: [],
      });
      assert.deepStrictEqual(bound.call(receiver, 1), {
        asyncId: asyncResource.asyncId(),
        self: expectedSelf,
        args: [1],
      });
      assert.deepStrictEqual(bound.call(receiver, 1, undefined), {
        asyncId: asyncResource.asyncId(),
        self: expectedSelf,
        args: [1, undefined],
      });
      assert.deepStrictEqual(bound.call(receiver, 1, 2, 3, 4, 5), {
        asyncId: asyncResource.asyncId(),
        self: expectedSelf,
        args: [1, 2, 3, 4, 5],
      });

      if (thisArg !== undefined) {
        assert.throws(() => new bound(), TypeError);
      }
    }

    let ctorAsyncId;
    let ctorThis;
    let ctorArgs;
    const targetCtor = [
      function() {
        ctorAsyncId = executionAsyncId(); ctorThis = this; ctorArgs = [...arguments];
      },
      function(a) {
        ctorAsyncId = executionAsyncId(); ctorThis = this; ctorArgs = [...arguments];
      },
      function(a, b) {
        ctorAsyncId = executionAsyncId(); ctorThis = this; ctorArgs = [...arguments];
      },
      function(a, b, c) {
        ctorAsyncId = executionAsyncId(); ctorThis = this; ctorArgs = [...arguments];
      },
      function(a, b, c, d) {
        ctorAsyncId = executionAsyncId(); ctorThis = this; ctorArgs = [...arguments];
      },
      function(a, b, c, d, e) {
        ctorAsyncId = executionAsyncId(); ctorThis = this; ctorArgs = [...arguments];
      },
    ][i];
    const Ctor = asyncResource.bind(targetCtor);
    const inst = new Ctor(1, 2);
    assert.strictEqual(inst instanceof Ctor, true);
    assert.strictEqual(ctorThis, inst);
    assert.strictEqual(ctorAsyncId, asyncResource.asyncId());
    assert.deepStrictEqual(ctorArgs, [1, 2]);
  }

  // Special length values must not be coerced.
  const specialLengths = [
    -0,
    NaN,
    1.5,
    '2',
    'x',
    Symbol('len'),
    2n,
    { __proto__: null },
    { valueOf() { throw new Error('must not coerce length'); } },
  ];
  for (const val of specialLengths) {
    const target = Object.defineProperty(() => {}, 'length', { value: val });
    for (const thisArg of [undefined, foo]) {
      const bound = asyncResource.bind(target, thisArg);
      assert.ok(Object.is(bound.length, val));
      assert.deepStrictEqual(
        Object.getOwnPropertyDescriptor(bound, 'length'),
        { value: val, writable: false, enumerable: false, configurable: true },
      );
    }
  }

  // fn.length is read once and runInAsyncScope lookup order is preserved.
  for (const len of [0, 2, 5]) {
    for (const thisArg of [undefined, foo]) {
      const order = [];
      const customResource = new AsyncResource('order-test');
      const origRun = customResource.runInAsyncScope;
      Object.defineProperty(customResource, 'runInAsyncScope', {
        configurable: true,
        get() {
          order.push('runInAsyncScope');
          return origRun;
        },
      });
      const target = Object.defineProperty(() => 42, 'length', {
        get() {
          order.push('length');
          return len;
        },
      });
      const bound = customResource.bind(target, thisArg);
      assert.strictEqual(bound.length, len);
      assert.deepStrictEqual(
        order,
        thisArg === undefined ? ['length'] : ['runInAsyncScope', 'length'],
      );
      assert.strictEqual(bound(), 42);
      assert.deepStrictEqual(
        order,
        thisArg === undefined ?
          ['length', 'runInAsyncScope'] :
          ['runInAsyncScope', 'length'],
      );
    }
  }
}
