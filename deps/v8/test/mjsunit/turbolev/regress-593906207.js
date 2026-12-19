// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbolev

// Ensure Turbolev does not elide RangeError when truncating or discarding an
// overflowing BigInt left shift (see crbug.com/593906207).

function testTruncatedShiftLeft(a) {
  return BigInt.asIntN(62, a << 1073741823n) + 1n;
}
%PrepareFunctionForOptimization(testTruncatedShiftLeft);
assertEquals(1n, testTruncatedShiftLeft(0n));
%OptimizeFunctionOnNextCall(testTruncatedShiftLeft);
assertEquals(1n, testTruncatedShiftLeft(0n));
assertOptimized(testTruncatedShiftLeft);
assertThrows(() => testTruncatedShiftLeft(2n), RangeError);

function testTruncatedNegativeShiftRight(a) {
  return BigInt.asIntN(62, a >> -1073741823n) + 1n;
}
%PrepareFunctionForOptimization(testTruncatedNegativeShiftRight);
assertEquals(1n, testTruncatedNegativeShiftRight(0n));
%OptimizeFunctionOnNextCall(testTruncatedNegativeShiftRight);
assertEquals(1n, testTruncatedNegativeShiftRight(0n));
assertOptimized(testTruncatedNegativeShiftRight);
assertThrows(() => testTruncatedNegativeShiftRight(2n), RangeError);

const largeShift = 2n ** 62n;
function testTruncatedLargeShiftLeft(a) {
  return BigInt.asIntN(62, a << largeShift);
}
%PrepareFunctionForOptimization(testTruncatedLargeShiftLeft);
assertEquals(0n, testTruncatedLargeShiftLeft(0n));
%OptimizeFunctionOnNextCall(testTruncatedLargeShiftLeft);
assertEquals(0n, testTruncatedLargeShiftLeft(0n));
assertOptimized(testTruncatedLargeShiftLeft);
assertThrows(() => testTruncatedLargeShiftLeft(1n), RangeError);

function testUnusedShiftLeft(a) {
  const b = a + 0n;
  b << 1073741823n;
  return 42;
}
%PrepareFunctionForOptimization(testUnusedShiftLeft);
assertEquals(42, testUnusedShiftLeft(0n));
%OptimizeFunctionOnNextCall(testUnusedShiftLeft);
assertEquals(42, testUnusedShiftLeft(0n));
assertOptimized(testUnusedShiftLeft);
assertThrows(() => testUnusedShiftLeft(2n), RangeError);
