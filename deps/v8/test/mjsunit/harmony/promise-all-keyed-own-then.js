// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --js-await-dictionary --allow-natives-syntax

d8.file.execute('test/mjsunit/test-async.js');

// An own `.then` property on a native Promise instance overrides
// Promise.prototype.then. Kept in its own file because defining `.then` on a
// Promise permanently invalidates the isolate-wide Promise#then protector.
(function TestOwnThenOnNativePromise() {
  const p = Promise.resolve(1);
  let ownThenCalled = false;
  p.then = (onFulfilled) => {
    ownThenCalled = true;
    onFulfilled(99);
  };

  testAsync(assert => {
    assert.plan(2);
    Promise.allKeyed({a: p}).then(res => {
      assert.equals(true, ownThenCalled);
      assert.equals(99, res.a);
    }, assert.unreachable);
  });
})();
