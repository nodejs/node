// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Tests that the final element closure of Promise.all, Promise.allSettled, and
// Promise.any returns the result of calling resultCapability.[[Resolve]] /
// [[Reject]], while non-final and duplicate calls return undefined.

const inputFactories = [
  (a, b) => [a, b],
  (a, b) => new Set([a, b]),
];

(function TestPromiseAllClosureReturnValue() {
  for (const makeInput of inputFactories) {
    const sentinel = {sentinel: true};
    let fA, fB, resolvedWith;
    function Ctor(executor) {
      executor((v) => {
        resolvedWith = v;
        return sentinel;
      }, () => assertUnreachable());
    }
    Ctor.resolve = (v) => v;
    Promise.all.call(
        Ctor,
        makeInput(
            {
              then(f) {
                fA = f;
              }
            },
            {
              then(f) {
                fB = f;
              }
            }));
    assertSame(undefined, fB('B1'));
    assertSame(undefined, fB('B2'));
    assertSame(sentinel, fA('A1'));
    assertEquals(['A1', 'B1'], resolvedWith);
    resolvedWith = null;
    assertSame(undefined, fA('A2'));
    assertSame(null, resolvedWith);
  }
})();

(function TestPromiseAllSettledClosureReturnValue() {
  for (const makeInput of inputFactories) {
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
      Promise.allSettled.call(
          Ctor,
          makeInput(
              {
                then(f, r) {
                  fA = f;
                  rA = r;
                }
              },
              {
                then(f, r) {
                  fB = f;
                  rB = r;
                }
              }));
      if (rejectLast) {
        assertSame(undefined, fA('okA'));
        assertSame(undefined, rA('ignoredA'));
        assertSame(sentinel, rB('errB'));
      } else {
        assertSame(undefined, rB('errB'));
        assertSame(undefined, fB('ignoredB'));
        assertSame(sentinel, fA('okA'));
      }
      assertEquals(
          [
            {status: 'fulfilled', value: 'okA'},
            {status: 'rejected', reason: 'errB'},
          ],
          settledWith);
      settledWith = null;
      assertSame(undefined, rejectLast ? rB('ignoredB1') : fA('ignoredA1'));
      assertSame(undefined, rejectLast ? fB('ignoredB2') : rA('ignoredA2'));
      assertSame(null, settledWith);
    }
  }
})();

(function TestPromiseAnyClosureReturnValue() {
  const sentinel = {sentinel: true};
  let rA, rB, rejectedWith;
  function Ctor(executor) {
    executor(() => assertUnreachable(), (e) => {
      rejectedWith = e;
      return sentinel;
    });
  }
  Ctor.resolve = (v) => v;
  Promise.any.call(Ctor, [
    {
      then(_, r) {
        rA = r;
      }
    },
    {
      then(_, r) {
        rB = r;
      }
    },
  ]);
  assertSame(undefined, rB('errB'));
  assertSame(undefined, rB('errB2'));
  assertSame(sentinel, rA('errA'));
  assertInstanceof(rejectedWith, AggregateError);
  assertEquals(['errA', 'errB'], rejectedWith.errors);
  rejectedWith = null;
  assertSame(undefined, rA('errA2'));
  assertSame(null, rejectedWith);
})();
