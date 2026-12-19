// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Array.fromAsync iterator close semantics (AsyncIteratorClose):
// - a normal completion (done: true) does not call return()
// - an abrupt completion from the mapper closes the iterator, awaiting the
//   result of return() before the returned promise is rejected
// - a return() that throws or rejects does not mask the mapper's error, and
//   the iterator is not closed a second time

// assertPromiseResult does not notice a promise that never settles, and that
// is the failure mode under test. Count the promises that are expected to
// settle and check from a task that they all did.
let pending = 0;
function assertSettles(promise, onFulfilled, onRejected) {
  pending++;
  assertPromiseResult(
      promise,
      (v) => {
        pending--;
        onFulfilled(v);
      },
      (e) => {
        pending--;
        onRejected(e);
      });
}
setTimeout(() => assertEquals(0, pending, 'Array.fromAsync never settled'));

function throwingMapper() {
  throw new Error('mapfn throws');
}

async function rejectingMapper() {
  throw new Error('mapfn throws');
}

// Returns an async iterable that yields values forever and whose `return`
// property is defined by `returnDescriptor`. If `sync` is true, the iterable
// is a sync iterable, so Array.fromAsync wraps it in an async-from-sync
// iterator.
function makeIterable(returnDescriptor, sync = false) {
  const iterator = {
    next() {
      return sync ? {value: 1, done: false} :
                    Promise.resolve({value: 1, done: false});
    },
  };
  Object.defineProperty(iterator, 'return', returnDescriptor);
  const key = sync ? Symbol.iterator : Symbol.asyncIterator;
  return {
    [key]() {
      return iterator;
    }
  };
}

(function TestExhaustedIteratorNotClosed() {
  let returnCalled = false;
  const iterator = {
    i: 0,
    next() {
      return Promise.resolve(
          this.i < 2 ? {value: this.i++, done: false} :
                       {value: undefined, done: true});
    },
    return() {
      returnCalled = true;
      return Promise.resolve({done: true});
    },
    [Symbol.asyncIterator]() {
      return this;
    }
  };
  assertSettles(Array.fromAsync(iterator), (result) => {
    assertEquals([0, 1], result);
    assertFalse(returnCalled);
  }, assertUnreachable);
})();

(function TestCloseAwaitedBeforeRejection() {
  const order = [];
  const iterable = makeIterable({
    value() {
      order.push('return called');
      return new Promise((resolve) => {
        Promise.resolve().then(() => {
          order.push('return settled');
          resolve({done: true});
        });
      });
    }
  });
  assertSettles(
      Array.fromAsync(iterable, throwingMapper), assertUnreachable, (e) => {
        assertEquals('mapfn throws', e.message);
        assertEquals(['return called', 'return settled'], order);
      });
})();

// Each case makes closing the iterator fail in a different way. In every
// case the promise must reject with the mapper's error, and `return` must be
// looked up exactly once.
const kFailingCloseCases = {
  'return() rejects': (counter) => ({
    value() {
      counter.count++;
      return Promise.reject(new Error('return rejects'));
    }
  }),
  'return() throws': (counter) => ({
    value() {
      counter.count++;
      throw new Error('return throws');
    }
  }),
  'return getter throws': (counter) => ({
    get() {
      counter.count++;
      throw new Error('return getter throws');
    }
  }),
  'return is not callable': (counter) => ({
    get() {
      counter.count++;
      return 123;
    }
  }),
  'return is a non-callable object': (counter) => ({
    get() {
      counter.count++;
      return {};
    }
  }),
};

(function TestFailingCloseDoesNotMaskError() {
  for (const [name, makeDescriptor] of Object.entries(kFailingCloseCases)) {
    for (const sync of [false, true]) {
      // A sync return() that returns a rejected promise is not a failing
      // close: async-from-sync only reads `done` and `value` from the result.
      if (sync && name === 'return() rejects') continue;
      for (const mapper of [throwingMapper, rejectingMapper]) {
        const label = `${name} (sync: ${sync}, mapper: ${mapper.name})`;
        const counter = {count: 0};
        const iterable = makeIterable(makeDescriptor(counter), sync);
        assertSettles(
            Array.fromAsync(iterable, mapper), assertUnreachable, (e) => {
              assertEquals('mapfn throws', e.message, label);
              assertEquals(1, counter.count, label);
            });
      }
    }
  }
})();

// Per AsyncIteratorClose step 5, a throw completion is returned before the
// result of return() is checked to be an object, so a non-object result does
// not turn into a TypeError.
(function TestNonObjectCloseResultIgnored() {
  for (const sync of [false, true]) {
    let returnCalls = 0;
    const iterable = makeIterable({
      value() {
        returnCalls++;
        return sync ? 42 : Promise.resolve(42);
      }
    }, sync);
    assertSettles(
        Array.fromAsync(iterable, throwingMapper), assertUnreachable, (e) => {
          assertEquals('mapfn throws', e.message, `sync: ${sync}`);
          assertEquals(1, returnCalls, `sync: ${sync}`);
        });
  }
})();
