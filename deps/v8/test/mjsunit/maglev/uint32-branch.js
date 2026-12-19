// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev

function check(f, cases) {
  %PrepareFunctionForOptimization(f);
  for (const [a, b, expected] of cases) assertEquals(expected, f(a, b));
  %OptimizeMaglevOnNextCall(f);
  for (const [a, b, expected] of cases) assertEquals(expected, f(a, b));
  assertMaglevved(f);
}

function Uint32LessThan(a, b) {
  return (a >>> 0) < (b >>> 0) ? 1 : 2;
}
check(Uint32LessThan, [
  [0x7fffffff, 0x80000000, 1],
  [0x80000000, 0x7fffffff, 2],
  [0xffffffff, 0, 2],
  [0, 0xffffffff, 1],
  [0xffffffff, 0xffffffff, 2],
]);

function Uint32LessThanOrEqual(a, b) {
  return (a >>> 0) <= (b >>> 0) ? 1 : 2;
}
check(Uint32LessThanOrEqual, [
  [0x7fffffff, 0x80000000, 1],
  [0x80000000, 0x7fffffff, 2],
  [0xffffffff, 0xffffffff, 1],
]);

function Uint32GreaterThan(a, b) {
  return (a >>> 0) > (b >>> 0) ? 1 : 2;
}
check(Uint32GreaterThan, [
  [0x7fffffff, 0x80000000, 2],
  [0x80000000, 0x7fffffff, 1],
  [0xffffffff, 0xffffffff, 2],
]);

function Uint32GreaterThanOrEqual(a, b) {
  return (a >>> 0) >= (b >>> 0) ? 1 : 2;
}
check(Uint32GreaterThanOrEqual, [
  [0x7fffffff, 0x80000000, 2],
  [0x80000000, 0x7fffffff, 1],
  [0xffffffff, 0xffffffff, 1],
]);

function Uint32Equal(a, b) {
  return (a >>> 0) === (b >>> 0) ? 1 : 2;
}
check(Uint32Equal, [[-1, 0xffffffff, 1], [0x80000000, 0x7fffffff, 2]]);

function Uint32NotEqual(a, b) {
  return (a >>> 0) !== (b >>> 0) ? 1 : 2;
}
check(Uint32NotEqual, [[-1, 0xffffffff, 2], [0x80000000, 0x7fffffff, 1]]);

function MixedLessThan(a, b) {
  return (a | 0) < (b >>> 0) ? 1 : 2;
}
check(MixedLessThan, [[-1, -1, 1], [1, 0, 2]]);

function Uint32LessThanNumber(a, b) {
  return (a >>> 0) < b ? 1 : 2;
}
check(Uint32LessThanNumber, [
  [0xffffffff, 0x100000000, 1],
  [0, NaN, 2],
  [0, 0.5, 1],
  [1, 0.5, 2],
]);

function Uint32LessThanValue(a, b) {
  return (a >>> 0) < (b >>> 0);
}
check(Uint32LessThanValue, [
  [0x7fffffff, 0x80000000, true],
  [0x80000000, 0x7fffffff, false],
  [0xffffffff, 0, false],
  [0, 0xffffffff, true],
  [0xffffffff, 0xffffffff, false],
]);
