// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev --turbolev-non-eager-loop-peeling

// Non-eager loop peeling can remap a loop-header Phi directly to its entry
// InlinedAllocation in the peeled iteration's cloned lazy deopt frame. Even
// though unwrapping sees unwrapped == node, lazy-frame receiver/closure slots
// must remain materialized so stack walks (e.g. Error.stack) do not observe an
// elided object.

function captureStack() { return new Error().stack.length > 0; }
%NeverOptimizeFunction(captureStack);

Object.prototype.method = function(flag) { return captureStack() && flag; };
Object.defineProperty(Object.prototype, 'getter', {
  get() { return captureStack(); },
  configurable: true,
});
const other = {a: 1};

function testMethodReceiver(n) {
  let o = {a: 1};
  let r = 0;
  for (let i = 0; i < n; i++) {
    %AssertPeeled();
    if (o.method(true)) r++;
    o = other;
  }
  return r;
}

function testGetterReceiver(n) {
  let o = {a: 1};
  let r = 0;
  for (let i = 0; i < n; i++) {
    %AssertPeeled();
    if (o.getter) r++;
    o = other;
  }
  return r;
}

function testNestedReceiver(n) {
  let o = {a: 1};
  let r = 0;
  for (let i = 0; i < n; i++) {
    %AssertPeeled();
    if (o.method(o.getter)) r++;
    o = other;
  }
  return r;
}

const getterFn = Object.getOwnPropertyDescriptor(Object.prototype, 'getter').get;
for (const fn of [
  testMethodReceiver,
  testGetterReceiver,
  testNestedReceiver,
]) {
  %PrepareFunctionForOptimization(Object.prototype.method);
  %PrepareFunctionForOptimization(getterFn);
  %PrepareFunctionForOptimization(fn);
  assertEquals(3, fn(3));
  assertEquals(4, fn(4));
  assertEquals(5, fn(5));
  %OptimizeFunctionOnNextCall(fn);
  assertEquals(3, fn(3));
  assertEquals(10, fn(10));
}
