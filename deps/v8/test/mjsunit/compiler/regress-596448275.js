// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbofan

function testNoDeoptLoop(fn, lhs, rhs, expected) {
  %PrepareFunctionForOptimization(fn);
  assertEquals(expected, fn(lhs, rhs));
  assertEquals(expected, fn(lhs, rhs));
  %OptimizeFunctionOnNextCall(fn);
  assertEquals(expected, fn(lhs, rhs));
  assertOptimized(fn);
}

const objReturningBigInt = {valueOf() { return 2n; }};

testNoDeoptLoop((a, b) => a == b, 1n, null, false);
testNoDeoptLoop((a, b) => a == b, 1n, undefined, false);
testNoDeoptLoop((a, b) => a == b, 1n, Symbol(), false);
testNoDeoptLoop((a, b) => a == b, 1n, objReturningBigInt, false);
testNoDeoptLoop((a, b) => a == b, objReturningBigInt, 1n, false);

testNoDeoptLoop((a, b) => a != b, 1n, null, true);
testNoDeoptLoop((a, b) => a != b, 1n, undefined, true);
testNoDeoptLoop((a, b) => a != b, 1n, Symbol(), true);
testNoDeoptLoop((a, b) => a != b, 1n, objReturningBigInt, true);
testNoDeoptLoop((a, b) => a != b, objReturningBigInt, 1n, true);

// Also verify feedback widens after initial BigInt64 specialization.
function testWidenAfterBigInt(fn, rhs, expected) {
  %PrepareFunctionForOptimization(fn);
  assertFalse(fn(1n, 2n));
  %OptimizeFunctionOnNextCall(fn);
  assertFalse(fn(1n, 2n));
  assertOptimized(fn);

  %PrepareFunctionForOptimization(fn);
  assertEquals(expected, fn(1n, rhs));
  assertUnoptimized(fn);
  %OptimizeFunctionOnNextCall(fn);
  assertEquals(expected, fn(1n, rhs));
  assertOptimized(fn);
}

testWidenAfterBigInt((a, b) => a == b, null, false);
testWidenAfterBigInt((a, b) => a == b, objReturningBigInt, false);
