// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev

// An InlinedAllocation returned from a non-eagerly inlined callee replaces a
// call node that may already have escaping users (via OverwriteWithIdentityTo).
// It must be marked escaped_during_build so a subsequently inlined callee does
// not forward the VirtualObject's stale initial elements via spread or apply.

function makeArray() { return [1, 2, 3]; }
function makeArgs() { return arguments; }
function makeRest(...r) { return r; }
%DisableEagerInlining(makeArray);
%DisableEagerInlining(makeArgs);
%DisableEagerInlining(makeRest);

function mutate(a) {
  a[0] = 42;
  a[1] = 'x';
}
%NeverOptimizeFunction(mutate);

function join3(a, b, c) { return a + '|' + b + '|' + c; }
%NeverOptimizeFunction(join3);

function callSpread(arr) { return join3(...arr); }
function callApply(arr) { return join3.apply(undefined, arr); }
%DisableEagerInlining(callSpread);
%DisableEagerInlining(callApply);

function testArraySpread() {
  let x = makeArray();
  mutate(x);
  return callSpread(x);
}
function testArgsApply() {
  let x = makeArgs(1, 2, 3);
  mutate(x);
  return callApply(x);
}
function testRestSpread() {
  let x = makeRest(1, 2, 3);
  mutate(x);
  return callSpread(x);
}
function testRestElementStore() {
  let x = makeRest(1, 2, 3);
  x[2] = 7;
  return callSpread(x);
}
function testRestTruncateLength() {
  let x = makeRest(1, 2, 3);
  x.length = 1;
  return callSpread(x);
}
function testRestPushShift() {
  let x = makeRest(1, 2, 3);
  x.push(9);
  x.shift();
  return callApply(x);
}

for (const fn of [
  testArraySpread,
  testArgsApply,
  testRestSpread,
  testRestElementStore,
  testRestTruncateLength,
  testRestPushShift,
]) {
  %PrepareFunctionForOptimization(makeArray);
  %PrepareFunctionForOptimization(makeArgs);
  %PrepareFunctionForOptimization(makeRest);
  %PrepareFunctionForOptimization(callSpread);
  %PrepareFunctionForOptimization(callApply);
  %PrepareFunctionForOptimization(fn);
  const expected = fn();
  assertEquals(expected, fn());
  %OptimizeFunctionOnNextCall(fn);
  assertEquals(expected, fn());
  assertEquals(expected, fn());
}
