// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --js-await-dictionary --allow-natives-syntax

d8.file.execute('test/mjsunit/test-async.js');

// =============================================================================
// Basic smoke tests (including `undefined` values so PromiseHole isn't confused
// with `undefined`).
// =============================================================================

(function TestBasicAllKeyedResolved() {
  testAsync(assert => {
    assert.plan(6);
    Promise
        .allKeyed({
          a: Promise.resolve(1),
          b: 2,
          c: Promise.resolve(undefined),
          d: undefined,
        })
        .then(res => {
          assert.equals(null, Object.getPrototypeOf(res));
          assert.equals(['a', 'b', 'c', 'd'], Reflect.ownKeys(res));
          assert.equals(1, res.a);
          assert.equals(2, res.b);
          assert.equals(undefined, res.c);
          assert.equals(undefined, res.d);
        }, assert.unreachable);
  });
})();

(function TestBasicAllKeyedRejected() {
  testAsync(assert => {
    assert.plan(1);
    Promise
        .allKeyed({
          ok: Promise.resolve(1),
          bad: Promise.reject('boom'),
        })
        .then(assert.unreachable, err => {
          assert.equals('boom', err);
        });
  });
})();

(function TestBasicAllSettledKeyed() {
  testAsync(assert => {
    assert.plan(4);
    Promise
        .allSettledKeyed({
          ok: Promise.resolve(1),
          bad: Promise.reject('boom'),
        })
        .then(res => {
          assert.equals(null, Object.getPrototypeOf(res));
          assert.equals(['ok', 'bad'], Reflect.ownKeys(res));
          assert.equals({status: 'fulfilled', value: 1}, res.ok);
          assert.equals({status: 'rejected', reason: 'boom'}, res.bad);
        }, assert.unreachable);
  });
})();

// =============================================================================
// Spec behavior not currently covered by test262.
// =============================================================================

// GetPromiseResolve runs before checking that `promises` is an Object, and a
// throwing capability.[[Reject]] propagates synchronously for non-object
// `promises`.
(function TestGetPromiseResolveBeforeNonObjectCheck() {
  for (const fn of [Promise.allKeyed, Promise.allSettledKeyed]) {
    const log = [];
    const resolveErr = new Error('resolve getter threw');
    let rejectedWith;
    function Ctor(executor) {
      log.push('ctor');
      executor(() => assertUnreachable(), (e) => {
        rejectedWith = e;
      });
    }
    Object.defineProperty(Ctor, 'resolve', {
      get() {
        log.push('get resolve');
        throw resolveErr;
      }
    });
    fn.call(Ctor, null);
    assertEquals(['ctor', 'get resolve'], log);
    assertSame(resolveErr, rejectedWith);

    const rejectErr = new Error('reject threw');
    function ThrowingRejectCtor(executor) {
      executor(() => assertUnreachable(), (err) => {
        assertInstanceof(err, TypeError);
        throw rejectErr;
      });
    }
    ThrowingRejectCtor.resolve = Promise.resolve;
    assertThrows(() => fn.call(ThrowingRejectCtor, 42), Error, 'reject threw');
  }
})();

// Special keys: __proto__ as an own data property and array-index boundary keys
// (2**32 - 2 vs 2**32 - 1).
(function TestSpecialAndBoundaryIndexKeys() {
  const sym = Symbol('s');
  const input = {};
  Object.defineProperty(input, '__proto__', {
    value: Promise.resolve('protoVal'),
    enumerable: true,
    configurable: true,
    writable: true,
  });
  input['4294967294'] = Promise.resolve('maxIdx');
  input['4294967295'] = Promise.resolve('notIdx');
  input['0'] = Promise.resolve('zero');
  input[sym] = Promise.resolve('symVal');

  testAsync(assert => {
    assert.plan(7);
    Promise.allKeyed(input).then(res => {
      assert.equals(null, Object.getPrototypeOf(res));
      assert.equals(
          ['0', '4294967294', '__proto__', '4294967295', sym],
          Reflect.ownKeys(res));
      assert.equals('zero', res['0']);
      assert.equals('maxIdx', res['4294967294']);
      assert.equals(
          'protoVal', Object.getOwnPropertyDescriptor(res, '__proto__').value);
      assert.equals('notIdx', res['4294967295']);
      assert.equals('symVal', res[sym]);
    }, assert.unreachable);
  });
})();

// Mid-loop mutations: [[OwnPropertyKeys]] is snapshotted once while
// [[GetOwnProperty]] observes live deletions and enumerability changes (also
// exercises in-place compaction of `allKeys`).
(function TestMidLoopPropertyMutations() {
  const obj = {
    get a() {
      delete obj.deleted;
      Object.defineProperty(obj, 'madeHidden', {enumerable: false});
      obj.addedLater = Promise.resolve('shouldNotAppear');
      return Promise.resolve('aVal');
    },
    deleted: Promise.resolve('gone'),
    madeHidden: Promise.resolve('hidden'),
    kept: Promise.resolve('keptVal'),
  };

  testAsync(assert => {
    assert.plan(4);
    Promise.allKeyed(obj).then(res => {
      assert.equals(null, Object.getPrototypeOf(res));
      assert.equals(['a', 'kept'], Reflect.ownKeys(res));
      assert.equals('aVal', res.a);
      assert.equals('keptVal', res.kept);
    }, assert.unreachable);
  });
})();

// The final Promise.allKeyed element closure returns the return value of
// resultCapability.[[Resolve]]; non-final and post-settlement calls return
// undefined without re-resolving.
(function TestAllKeyedClosureReturnValue() {
  const sentinel = {sentinel: true};
  let fA, fB, resolvedWith;
  function Ctor(executor) {
    executor((v) => {
      resolvedWith = v;
      return sentinel;
    }, () => assertUnreachable());
  }
  Ctor.resolve = (v) => v;
  Promise.allKeyed.call(Ctor, {
    a: {
      then(f) {
        fA = f;
      }
    },
    b: {
      then(f) {
        fB = f;
      }
    },
  });
  assertSame(undefined, fB('B1'));
  assertSame(sentinel, fA('A1'));
  assertEquals('A1', resolvedWith.a);
  assertEquals('B1', resolvedWith.b);
  resolvedWith = null;
  assertSame(undefined, fA('A2'));
  assertSame(null, resolvedWith);
})();

// The final Promise.allSettledKeyed element closure (fulfilled or rejected)
// returns the return value of resultCapability.[[Resolve]]; non-final and
// duplicate/post-settlement calls return undefined without re-resolving.
(function TestAllSettledKeyedClosureReturnValue() {
  for (const rejectLast of [false, true]) {
    const sentinel = {sentinel: true};
    let fA, rA, fB, rB, settledWith;
    function Ctor(executor) {
      executor((v) => {
        settledWith = v;
        return sentinel;
      }, () => assertUnreachable());
    }
    Ctor.resolve = (v) => v;
    Promise.allSettledKeyed.call(Ctor, {
      a: {
        then(f, r) {
          fA = f;
          rA = r;
        }
      },
      b: {
        then(f, r) {
          fB = f;
          rB = r;
        }
      },
    });
    if (rejectLast) {
      assertSame(undefined, fA('okA'));
      assertSame(undefined, rA('ignoredA'));
      assertSame(sentinel, rB('errB'));
    } else {
      assertSame(undefined, rB('errB'));
      assertSame(undefined, fB('ignoredB'));
      assertSame(sentinel, fA('okA'));
    }
    assertEquals({status: 'fulfilled', value: 'okA'}, settledWith.a);
    assertEquals({status: 'rejected', reason: 'errB'}, settledWith.b);
    settledWith = null;
    assertSame(undefined, rejectLast ? rB('ignoredB1') : fA('ignoredA1'));
    assertSame(undefined, rejectLast ? fB('ignoredB2') : rA('ignoredA2'));
    assertSame(null, settledWith);
  }
})();

// A saved element closure called after the loop aborts returns undefined and
// must not resolve.
(function TestSavedClosureAfterLoopAbort() {
  let saved, resolvedCalled = false, rejectedReason;
  const err = new Error('loop error');
  function Ctor(executor) {
    executor(
        () => {
          resolvedCalled = true;
        },
        (r) => {
          rejectedReason = r;
        });
  }
  Ctor.resolve = (v) => v;
  Promise.allKeyed.call(Ctor, {
    a: {
      then(f) {
        saved = f;
      }
    },
    b: {
      then() {
        throw err;
      }
    },
  });
  assertSame(err, rejectedReason);
  assertSame(undefined, saved('late'));
  assertFalse(resolvedCalled);
})();

// Object.prototype setters for status/value/reason must not fire
// (CreateDataPropertyOrThrow semantics).
(function TestObjectPrototypeSettersNotInvoked() {
  const setterDesc = (msg) => {
    const d = Object.create(null);
    d.configurable = true;
    d.set = () => assertUnreachable(msg);
    return d;
  };
  Object.defineProperty(Object.prototype, 'status', setterDesc('status'));
  Object.defineProperty(Object.prototype, 'value', setterDesc('value'));
  Object.defineProperty(Object.prototype, 'reason', setterDesc('reason'));
  try {
    testAsync(assert => {
      assert.plan(2);
      Promise
          .allSettledKeyed({
            ok: Promise.resolve(42),
            bad: Promise.reject('boom'),
          })
          .then(res => {
            assert.equals({status: 'fulfilled', value: 42}, res.ok);
            assert.equals({status: 'rejected', reason: 'boom'}, res.bad);
          }, assert.unreachable);
    });
  } finally {
    delete Object.prototype.status;
    delete Object.prototype.value;
    delete Object.prototype.reason;
  }
})();

// Cross-realm: TypeError and settled wrapper objects come from the called
// builtin's realm; foreign-realm promise input works.
(function TestCrossRealmBehavior() {
  const r = Realm.create();
  const OtherPromise = Realm.eval(r, 'Promise');
  const OtherTypeError = Realm.eval(r, 'TypeError');
  const OtherObjectPrototype = Realm.eval(r, 'Object.prototype');
  const foreignP = Realm.eval(r, 'Promise.resolve(99)');

  testAsync(assert => {
    assert.plan(7);
    assert.throwsAsync(
        OtherPromise.allKeyed.call(Promise, 123), OtherTypeError);
    assert.throwsAsync(
        OtherPromise.allSettledKeyed.call(Promise, 123), OtherTypeError);
    OtherPromise
        .allSettledKeyed({
          ok: Promise.resolve(1),
          bad: Promise.reject(2),
        })
        .then(res => {
          assert.equals(null, Object.getPrototypeOf(res));
          assert.equals(
              true, Object.getPrototypeOf(res.ok) === OtherObjectPrototype);
          assert.equals(
              true, Object.getPrototypeOf(res.bad) === OtherObjectPrototype);
        }, assert.unreachable);
    Promise.allKeyed({f: foreignP}).then(res => {
      assert.equals(null, Object.getPrototypeOf(res));
      assert.equals(99, res.f);
    }, assert.unreachable);
  });
})();

// Sync-settled thenable + pending promise + skipped non-enumerable key
// (exercises in-place key compaction, post-loop `values` resize preserving
// already-settled slots, and async result construction from `KeysSlot`).
(function TestSyncSettledThenableWithPendingAndSkippedKey() {
  function Ctor(executor) {
    return new Promise(executor);
  }
  Ctor.resolve = (v) => v;

  let resolvePending;
  const pending = new Promise(r => {
    resolvePending = r;
  });
  const syncInput = {};
  Object.defineProperty(syncInput, 'hidden', {
    value: {
      then() {
        assertUnreachable('hidden should be skipped');
      }
    },
    enumerable: false,
  });
  syncInput.sync = {
    then(onFulfilled) {
      onFulfilled('syncVal');
    }
  };
  syncInput.pending = pending;

  let rejectPending;
  const pendingReject = new Promise((_, rej) => {
    rejectPending = rej;
  });
  const settledInput = {};
  Object.defineProperty(settledInput, 'hidden', {
    value: {
      then() {
        assertUnreachable('hidden should be skipped');
      }
    },
    enumerable: false,
  });
  settledInput.syncRej = {
    then(_, onRejected) {
      onRejected('syncErr');
    }
  };
  settledInput.pending = pendingReject;

  testAsync(assert => {
    assert.plan(8);
    const p1 = Promise.allKeyed.call(Ctor, syncInput);
    const p2 = Promise.allSettledKeyed.call(Ctor, settledInput);
    resolvePending('asyncVal');
    rejectPending('asyncErr');
    p1.then(res => {
      assert.equals(null, Object.getPrototypeOf(res));
      assert.equals(['sync', 'pending'], Reflect.ownKeys(res));
      assert.equals('syncVal', res.sync);
      assert.equals('asyncVal', res.pending);
    }, assert.unreachable);
    p2.then(res => {
      assert.equals(null, Object.getPrototypeOf(res));
      assert.equals(['syncRej', 'pending'], Reflect.ownKeys(res));
      assert.equals({status: 'rejected', reason: 'syncErr'}, res.syncRej);
      assert.equals({status: 'rejected', reason: 'asyncErr'}, res.pending);
    }, assert.unreachable);
  });
})();

// Result object itself having a callable `then` property is assimilated by
// `resultCapability.[[Resolve]]` in Promise.allKeyed, whereas in
// Promise.allSettledKeyed `result.then` is a non-callable settled record.
(function TestResultObjectIsThenable() {
  let receivedThis;
  const thenFn = function(resolve) {
    receivedThis = this;
    resolve('assimilated');
  };

  testAsync(assert => {
    assert.plan(7);
    Promise.allKeyed({then: Promise.resolve(thenFn), a: Promise.resolve(1)})
        .then(res => {
          assert.equals('assimilated', res);
          assert.equals(null, Object.getPrototypeOf(receivedThis));
          assert.equals(1, receivedThis.a);
        }, assert.unreachable);

    Promise
        .allSettledKeyed({then: Promise.resolve(thenFn), a: Promise.resolve(1)})
        .then(res => {
          assert.equals(null, Object.getPrototypeOf(res));
          assert.equals(['then', 'a'], Reflect.ownKeys(res));
          assert.equals({status: 'fulfilled', value: thenFn}, res.then);
          assert.equals({status: 'fulfilled', value: 1}, res.a);
        }, assert.unreachable);
  });
})();

// Array (including sparse holes and non-enumerable `length`) and TypedArray
// inputs produce null-prototype ordinary objects with elements-backed keys.
(function TestArrayAndTypedArrayInput() {
  const arr = [Promise.resolve('zero'), , 2];
  const ta = new Int32Array([10, 20]);

  testAsync(assert => {
    assert.plan(17);
    Promise.allKeyed(arr).then(res => {
      assert.equals(null, Object.getPrototypeOf(res));
      assert.equals(false, Array.isArray(res));
      assert.equals(['0', '2'], Reflect.ownKeys(res));
      assert.equals('zero', res[0]);
      assert.equals(2, res[2]);
    }, assert.unreachable);

    Promise.allSettledKeyed(arr).then(res => {
      assert.equals(null, Object.getPrototypeOf(res));
      assert.equals(['0', '2'], Reflect.ownKeys(res));
      assert.equals({status: 'fulfilled', value: 'zero'}, res[0]);
      assert.equals({status: 'fulfilled', value: 2}, res[2]);
    }, assert.unreachable);

    Promise.allKeyed(ta).then(res => {
      assert.equals(null, Object.getPrototypeOf(res));
      assert.equals(['0', '1'], Reflect.ownKeys(res));
      assert.equals(10, res[0]);
      assert.equals(20, res[1]);
    }, assert.unreachable);

    Promise.allSettledKeyed(ta).then(res => {
      assert.equals(null, Object.getPrototypeOf(res));
      assert.equals(['0', '1'], Reflect.ownKeys(res));
      assert.equals({status: 'fulfilled', value: 10}, res[0]);
      assert.equals({status: 'fulfilled', value: 20}, res[1]);
    }, assert.unreachable);
  });
})();

// =============================================================================
// V8-specific tests (error messages and implementation invariants).
// =============================================================================

(function TestNonObjectReceiverErrorMessages() {
  const nonObjects = ['abc', 123, 123n, true, Symbol('foo'), null, undefined];
  for (const receiver of nonObjects) {
    assertThrows(
        () => Promise.allKeyed.call(receiver), TypeError,
        'Promise.allKeyed called on non-object');
    assertThrows(
        () => Promise.allSettledKeyed.call(receiver), TypeError,
        'Promise.allSettledKeyed called on non-object');
  }
})();

(function TestNonObjectArgumentErrorMessages() {
  const nonObjects = ['abc', 123, 123n, true, Symbol('foo'), null, undefined];
  testAsync(assert => {
    assert.plan(nonObjects.length * 2);
    for (const arg of nonObjects) {
      assert.throwsAsync(
          Promise.allKeyed(arg), TypeError,
          'Promise.allKeyed argument must be an object');
      assert.throwsAsync(
          Promise.allSettledKeyed(arg), TypeError,
          'Promise.allSettledKeyed argument must be an object');
    }
  });
})();

// > 2730 keys exercises NameDictionary growth past kMaxRegularCapacity (4096)
// in CreateKeyedPromiseCombinatorResultObject.
(function TestLargeDictionaryGrowth() {
  const big = {};
  const count = 3000;
  for (let i = 0; i < count; i++) {
    big['k' + i] = i % 2 === 0 ? Promise.resolve(i) : i;
  }
  const expectedKeys = Object.keys(big);

  testAsync(assert => {
    assert.plan(5);
    Promise.allKeyed(big).then(res => {
      assert.equals(null, Object.getPrototypeOf(res));
      assert.equals(expectedKeys, Object.keys(res));
      assert.equals(0, res.k0);
      assert.equals(1500, res.k1500);
      assert.equals(count - 1, res['k' + (count - 1)]);
    }, assert.unreachable);
  });
})();
