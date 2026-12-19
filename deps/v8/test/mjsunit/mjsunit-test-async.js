// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

d8.file.execute('test/mjsunit/test-async.js');

(function TestThrowsAsyncPromiseAndMatchers() {
  testAsync(assert => {
    assert.plan(6);
    assert.throwsAsync(Promise.reject('any value'));
    assert.throwsAsync(Promise.reject(null));
    assert.throwsAsync(Promise.reject(new TypeError('bad')), TypeError);
    assert.throwsAsync(Promise.reject(new TypeError('bad')), Error);
    assert.throwsAsync(
        Promise.reject(new TypeError('exact message')), TypeError,
        'exact message');
    assert.throwsAsync(
        Promise.reject(new RangeError('value 42 out of bounds')), RangeError,
        /value \d+ out of bounds/);
  }, 'throwsAsync/promise');
})();

(function TestThrowsAsyncFunctionAndChaining() {
  testAsync(assert => {
    assert.plan(2);
    assert
        .throwsAsync(
            async () => {
              await Promise.resolve();
              throw new RangeError('async boom');
            },
            RangeError, 'async boom')
        .then(
            res => assert.equals(undefined, res), assert.unexpectedRejection());
  }, 'throwsAsync/function-and-chaining');
})();

(function TestThrowsAsyncCrossRealmAndThenable() {
  const r = Realm.create();
  const OtherTypeError = Realm.eval(r, 'TypeError');
  const foreignRejected =
      Realm.eval(r, 'Promise.reject(new TypeError("foreign"))');

  let thenGetterCount = 0;
  const customThenable = {
    get then() {
      thenGetterCount++;
      return (onFulfilled, onRejected) => {
        Promise.resolve().then(() => onRejected(new Error('from thenable')));
      };
    },
  };

  testAsync(assert => {
    assert.plan(2);
    assert.throwsAsync(foreignRejected, OtherTypeError, 'foreign');
    assert.throwsAsync(customThenable, Error, 'from thenable');
  }, 'throwsAsync/cross-realm-and-thenable');
  assertEquals(1, thenGetterCount);
})();

(function TestAbortPaths() {
  function expectAbort(plan, fn, expected) {
    const aborts = [];
    testAsync(assert => {
      assert.abort_ = msg => aborts.push(msg);
      assert.plan(plan);
      fn(assert);
    }, 'abort-test');
    assertEquals(1, aborts.length);
    if (expected instanceof RegExp) {
      assertMatches(expected, aborts[0]);
    } else {
      assertEquals(expected, aborts[0]);
    }
  }

  const unreached = {
    get then() {
      assertUnreachable();
    },
  };

  expectAbort(
      0, assert => assert.throwsAsync(unreached, undefined),
      'invalid use of assert.throwsAsync, unknown type_opt given');
  expectAbort(
      0,
      assert =>
          Promise.resolve().then(() => assert.throwsAsync(unreached, 'bad')),
      'invalid use of assert.throwsAsync, type_opt must be a function');
  expectAbort(
      0,
      assert => Promise.resolve().then(
          () => assert.throwsAsync(
              () => {
                throw new TypeError('sync');
              },
              TypeError)),
      /^Promise function threw synchronously:\nTypeError: sync/);
  expectAbort(
      0,
      assert => assert.throwsAsync(
          {
            get then() {
              throw new Error('getter');
            },
          },
          Error),
      /^Getting \.then on promise threw synchronously:\nError: getter/);
  expectAbort(
      0,
      assert => Promise.resolve().then(() => assert.throwsAsync(42, TypeError)),
      'Expected a thenable, found 42');
  expectAbort(
      0, assert => assert.throwsAsync(() => undefined, TypeError),
      'Expected a thenable, found undefined');
  expectAbort(
      0,
      assert => assert.throwsAsync(
          {
            then() {
              throw new Error('call');
            },
          },
          Error),
      /^Calling \.then on promise threw synchronously:\nError: call/);
  expectAbort(
      0, assert => assert.throwsAsync(Promise.resolve('ok'), TypeError),
      'Failure (Promise did not throw exception, expected TypeError): ' +
          'expected <<throw>> found <"ok">');
  expectAbort(
      0, assert => assert.throwsAsync(Promise.resolve(42)),
      'Failure (Promise did not throw exception): ' +
          'expected <<throw>> found <42>');
  expectAbort(
      1,
      assert =>
          assert.throwsAsync(Promise.reject(new RangeError('x')), TypeError),
      /is not an instance of <TypeError> but of <RangeError>/);
  expectAbort(
      1,
      assert => assert.throwsAsync(
          Promise.reject(new TypeError('actual')), TypeError, 'expected'),
      'Failure (Error message): expected <"expected"> found <"actual">');
  expectAbort(
      1,
      assert => assert.throwsAsync(
          Promise.reject(new TypeError('actual')), TypeError, /nope/),
      'Failure (Error message): expected <should match \'/nope/\'> ' +
          'found <"actual">');
  expectAbort(
      1, assert => assert.throwsAsync(new Promise(() => {}), TypeError),
      'Expected asserts: 1, Actual asserts: 0');
  expectAbort(
      1, assert => assert.equals(1, 2, 'label'),
      'Failure (label): expected <1> found <2>');
  expectAbort(0, assert => assert.unreachable(), 'Failure: unreachable');
})();
