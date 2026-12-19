// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev

function testDivByNegConst(fn, divisor) {
  %PrepareFunctionForOptimization(fn);
  assertEquals(-2, fn(-2 * divisor));
  assertEquals(2, fn(2 * divisor));

  %OptimizeMaglevOnNextCall(fn);
  assertEquals(-2, fn(-2 * divisor));
  assertMaglevved(fn);
  assertEquals(2, fn(2 * divisor));
  assertMaglevved(fn);
}

// Covers magic.multiplier > 0 (-2, -3, -7) and magic.multiplier < 0 (-5, -1000).
function divNeg2(x) { return x / -2; }
function divNeg3(x) { return x / -3; }
function divNeg5(x) { return x / -5; }
function divNeg7(x) { return x / -7; }
function divNeg1000(x) { return x / -1000; }

testDivByNegConst(divNeg2, -2);
testDivByNegConst(divNeg3, -3);
testDivByNegConst(divNeg5, -5);
testDivByNegConst(divNeg7, -7);
testDivByNegConst(divNeg1000, -1000);

// Inexact division and -0 must still deopt and produce the right JS values.
assertEquals(-1.5, divNeg2(3));
assertTrue(Object.is(-0, divNeg3(0)));

// kMinInt divisor via an inlined Div with SignedSmall feedback.
(function testDivMinInt() {
  function div(a, b, run) {
    if (!run) return 0;
    return a / b;
  }
  function divMinInt(x, run) {
    return div(x | 0, 1 << 31, run);
  }
  %PrepareFunctionForOptimization(div);
  %PrepareFunctionForOptimization(divMinInt);
  assertEquals(2, div(4, 2, true));
  assertEquals(0, divMinInt(-2147483648, false));
  %OptimizeMaglevOnNextCall(divMinInt);
  assertEquals(1, divMinInt(-2147483648, true));
  assertMaglevved(divMinInt);
  assertEquals(-0.5, divMinInt(1073741824, true));
})();

// Exact dividends near INT32_MIN/INT32_MAX for both multiplier signs.
function testExtremeDividends(
    fn, divisor, minDividend, minExpected, maxDividend, maxExpected) {
  %PrepareFunctionForOptimization(fn);
  assertEquals(0, fn(-2147483648, false));
  assertEquals(-2, fn(-2 * divisor, true));

  %OptimizeMaglevOnNextCall(fn);
  assertEquals(minExpected, fn(minDividend, true));
  assertMaglevved(fn);
  assertEquals(maxExpected, fn(maxDividend, true));
  assertMaglevved(fn);
}

testExtremeDividends(
    (x, run) => { x = x | 0; return run ? x / -2 : 0; },
    -2, -2147483648, 1073741824, 2147483646, -1073741823);
testExtremeDividends(
    (x, run) => { x = x | 0; return run ? x / -5 : 0; },
    -5, -2147483645, 429496729, 2147483645, -429496729);
