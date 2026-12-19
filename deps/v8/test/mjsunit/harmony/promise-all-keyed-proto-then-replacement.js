// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --js-await-dictionary --allow-natives-syntax

d8.file.execute('test/mjsunit/test-async.js');

// Mid-loop replacement of Promise.prototype.then must be observed on both the
// current and subsequent entries. Kept in its own file because replacing
// Promise.prototype.then permanently invalidates the isolate-wide Promise#then
// protector.
(function TestMidLoopPromisePrototypeThenReplacement() {
  const origThen = Promise.prototype.then;
  let customThenCalls = 0;
  const p = Promise.resolve(2);
  const obj = {
    get a() {
      Promise.prototype.then = function(onFulfilled, onRejected) {
        customThenCalls++;
        return origThen.call(this, onFulfilled, onRejected);
      };
      return Promise.resolve(1);
    },
    b: p,
  };
  let combined;
  try {
    combined = Promise.allKeyed(obj);
  } finally {
    Promise.prototype.then = origThen;
  }

  testAsync(assert => {
    assert.plan(3);
    combined.then(res => {
      assert.equals(2, customThenCalls);
      assert.equals(1, res.a);
      assert.equals(2, res.b);
    }, assert.unreachable);
  });
})();
