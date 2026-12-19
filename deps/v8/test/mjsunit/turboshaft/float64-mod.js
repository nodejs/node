// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --turbofan
// Flags: --no-optimize-on-next-call-optimizes-to-maglev

// Exercise Float64Mod positive int32 lowering and its cold fallback.

function modValue(a, b) {
  return a % b;
}

const cases = [
  // Positive int32 operands on the fast path and zero dividend on the slow
  // path.
  [0, 1, 0],
  [0, 5, 0],
  [1, 1, 0],
  [7, 1, 0],
  [1, 7, 1],
  [7, 3, 1],
  [6, 3, 0],
  [100, 7, 2],
  [0x3fffffff, 1, 0],
  [0x3fffffff, 0x3ffffffe, 1],
  [0x3fffffff, 0x3fffffff, 0],
  [2000000000, 8, 0],
  [2000000000, 3, 2],
  [0x7fffffff, 3, 1],
  [0x7fffffff, 16, 15],

  // Zero divisors, negatives, -0, INT32_MIN, fractions, overflow, subnormals,
  // NaN, and infinities on the slow path.
  [0, 0, NaN],
  [5, 0, NaN],
  [-4, 2, -0],
  [-5, 2, -1],
  [4, -2, 0],
  [5, -3, 2],
  [-5, -3, -2],
  [-0, 5, -0],
  [5, -0, NaN],
  [-2147483648, -1, -0],
  [-2147483648, 2, -0],
  [-2147483648, 3, -2],
  [0.5, 2, 0.5],
  [5, 0.5, 0],
  [7.5, 2, 1.5],
  [7, 2.5, 2],
  [2147483647.5, 3, 1.5],
  [2147483648 - 2 ** -22, 2, 2 - 2 ** -22],
  [2147483648, 3, 2],
  [5e-324, 2, 5e-324],
  [-5e-324, 2, -5e-324],
  [Number.MAX_VALUE, 2, 0],
  [NaN, 2, NaN],
  [2, NaN, NaN],
  [Infinity, 2, NaN],
  [-Infinity, 2, NaN],
  [7, Infinity, 7],
  [7, -Infinity, 7],
  [-7, -Infinity, -7],
];

%PrepareFunctionForOptimization(modValue);
for (const [a, b, expected] of cases) {
  assertEquals(expected, modValue(a, b));
}
%OptimizeFunctionOnNextCall(modValue);
for (const [a, b, expected] of cases) {
  assertEquals(expected, modValue(a, b), `modValue(${a}, ${b})`);
}
assertOptimized(modValue);

// Positive constant operands strength-reduce Uint32Mod while preserving -0,
// NaN, and fractional results on the slow path.
const positiveConstMods = [
  [
    (x) => x % 1,
    [[7, 0], [4.5, 0.5], [-7, -0], [-7.5, -0.5], [-0, -0], [NaN, NaN]],
  ],
  [
    (x) => 1 % x,
    [[1, 0], [3, 1], [0.75, 0.25], [-3, 1], [0, NaN], [Infinity, 1]],
  ],
  [
    (x) => x % 3,
    [
      [7, 1], [9, 0], [2000000000, 2], [0x7fffffff, 1], [4.5, 1.5], [-7, -1],
      [-0, -0], [-6, -0], [NaN, NaN], [Infinity, NaN],
    ],
  ],
  [
    (x) => x % 8,
    [[21, 5], [2000000000, 0], [0x7fffffff, 7], [10.5, 2.5], [-16, -0]],
  ],
];
for (const [fn, fnCases] of positiveConstMods) {
  %PrepareFunctionForOptimization(fn);
  for (const [x, expected] of fnCases) {
    assertEquals(expected, fn(x));
  }
  %OptimizeFunctionOnNextCall(fn);
  for (const [x, expected] of fnCases) {
    assertEquals(expected, fn(x), `${fn}(${x})`);
  }
  assertOptimized(fn);
}

// Shared operands and self-mod reuse conversions across Float64Mod ops.
function multiUseMod(a, b, c) {
  return (a % b) + (a % c) + (a % a);
}
%PrepareFunctionForOptimization(multiUseMod);
multiUseMod(6, 2, 3);
multiUseMod(1.5, 2, 3);
%OptimizeFunctionOnNextCall(multiUseMod);
assertEquals(0, multiUseMod(6, 2, 3));
assertEquals(2, multiUseMod(6, 2, 4));
assertEquals(2, multiUseMod(7, 2, 3));
assertTrue(Number.isNaN(multiUseMod(0, 0, 0)));
assertOptimized(multiUseMod);

// Int32-to-Float64 inputs fold the round-trip checks away while keeping
// negative and zero operands exact on the slow path.
function float64ModHelper(a, b) {
  return a % b;
}
function int32InputMod(a, b) {
  return float64ModHelper(a | 0, b | 0);
}
%PrepareFunctionForOptimization(float64ModHelper);
%PrepareFunctionForOptimization(int32InputMod);
float64ModHelper(1.5, 2.5);
int32InputMod(7, 3);
int32InputMod(-6, 3);
%OptimizeFunctionOnNextCall(int32InputMod);
assertEquals(1, int32InputMod(7, 3));
assertEquals(0, int32InputMod(6, 3));
assertTrue(Object.is(-0, int32InputMod(-6, 3)));
assertEquals(-1, int32InputMod(-7, 3));
assertTrue(Number.isNaN(int32InputMod(7, 0)));
assertEquals(0, int32InputMod(0, 3));
assertOptimized(int32InputMod);

// Constant operands that are zero, negative, fractional, or NaN skip the fast
// path and emit only Float64Mod.
const nonPositiveConstMods = [
  [(x) => x % 0, [[7, NaN], [-0, NaN], [1.5, NaN]]],
  [(x) => x % -3, [[7, 1], [-7, -1], [-6, -0], [7.5, 1.5]]],
  [(x) => x % 1.5, [[7, 1], [-7, -1], [3, 0], [NaN, NaN]]],
  [(x) => x % NaN, [[7, NaN], [1.5, NaN]]],
  [(x) => -7 % x, [[3, -1], [7, -0], [1.5, -1], [0, NaN]]],
  [(x) => 0 % x, [[3, 0], [-3, 0], [0, NaN], [1.5, 0]]],
  [(x) => 7.5 % x, [[2, 1.5], [7, 0.5], [-2, 1.5], [Infinity, 7.5]]],
];
for (const [fn, fnCases] of nonPositiveConstMods) {
  %PrepareFunctionForOptimization(fn);
  for (const [x, expected] of fnCases) {
    assertEquals(expected, fn(x));
  }
  %OptimizeFunctionOnNextCall(fn);
  for (const [x, expected] of fnCases) {
    assertEquals(expected, fn(x), `${fn}(${x})`);
  }
  assertOptimized(fn);
}
