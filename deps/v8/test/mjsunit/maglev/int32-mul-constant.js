// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --maglev

const inputs = [
  0,
  1,
  -1,
  42,
  -42,
  0x3fffffff,
  0x40000000,
  0x7fffffff,
  -0x80000000,
];

function test(f, multiplier) {
  %PrepareFunctionForOptimization(f);
  f(1);
  f(2);
  %OptimizeMaglevOnNextCall(f);
  for (const input of inputs) {
    assertEquals(Math.imul(input, multiplier), f(input));
  }
  assertMaglevved(f);
}

function mul8(x) {
  return Math.imul(x, 8);
}
test(mul8, 8);

function mul1(x) {
  return Math.imul(x, 1);
}
test(mul1, 1);

function mul2(x) {
  return Math.imul(x, 2);
}
test(mul2, 2);

function mul1073741824(x) {
  return Math.imul(x, 1073741824);
}
test(mul1073741824, 1073741824);

function mul9(x) {
  return Math.imul(x, 9);
}
test(mul9, 9);

function mul1073741825(x) {
  return Math.imul(x, 1073741825);
}
test(mul1073741825, 1073741825);

function mul7(x) {
  return Math.imul(x, 7);
}
test(mul7, 7);

function mul17(x) {
  return Math.imul(x, 17);
}
test(mul17, 17);

function mulMinus8(x) {
  return Math.imul(x, -8);
}
test(mulMinus8, -8);

function mulInt32Min(x) {
  return Math.imul(x, -0x80000000);
}
test(mulInt32Min, -0x80000000);

function testWithOverflow(f, multiplier) {
  %PrepareFunctionForOptimization(f);
  f(1);
  f(2);
  %OptimizeMaglevOnNextCall(f);
  assertEquals(0, f(0));
  assertEquals(42 * multiplier, f(42));
  assertEquals(-42 * multiplier, f(-42));
  assertEquals(-0x80000000, f(-0x10000000));
  assertMaglevved(f);

  assertEquals(-0x10000001 * multiplier, f(-0x10000001));
  assertUnoptimized(f);

  const minusZeroFunction = copyFunctionWithFreshFeedback(f);
  %PrepareFunctionForOptimization(minusZeroFunction);
  minusZeroFunction(1);
  minusZeroFunction(2);
  %OptimizeMaglevOnNextCall(minusZeroFunction);
  assertEquals(-0, minusZeroFunction(-0));
  assertUnoptimized(minusZeroFunction);
}

function numberMul8(x) {
  return x * 8;
}
testWithOverflow(numberMul8, 8);

function numberMul9(x) {
  return x * 9;
}

%PrepareFunctionForOptimization(numberMul9);
numberMul9(1);
numberMul9(2);
%OptimizeMaglevOnNextCall(numberMul9);
assertEquals(0, numberMul9(0));
assertEquals(378, numberMul9(42));
assertMaglevved(numberMul9);
assertEquals(0x10000000 * 9, numberMul9(0x10000000));
assertUnoptimized(numberMul9);

function numberMulMinus8(x) {
  return x * -8;
}

%PrepareFunctionForOptimization(numberMulMinus8);
numberMulMinus8(1);
numberMulMinus8(2);
%OptimizeMaglevOnNextCall(numberMulMinus8);
assertEquals(-0, numberMulMinus8(0));
assertUnoptimized(numberMulMinus8);

function numberMul8LiveInput(x) {
  const y = x | 0;
  return (y * 8) + y;
}

%PrepareFunctionForOptimization(numberMul8LiveInput);
numberMul8LiveInput(1);
numberMul8LiveInput(2);
%OptimizeMaglevOnNextCall(numberMul8LiveInput);
assertEquals(378, numberMul8LiveInput(42));
assertMaglevved(numberMul8LiveInput);
assertEquals(0x90000000, numberMul8LiveInput(0x10000000));
assertUnoptimized(numberMul8LiveInput);

function mathImul8LiveInput(x) {
  const y = x | 0;
  return Math.imul(y, 8) + y;
}

%PrepareFunctionForOptimization(mathImul8LiveInput);
mathImul8LiveInput(1);
mathImul8LiveInput(2);
%OptimizeMaglevOnNextCall(mathImul8LiveInput);
assertEquals(378, mathImul8LiveInput(42));
assertMaglevved(mathImul8LiveInput);

function mathImul2LiveInput(x) {
  const y = x | 0;
  return Math.imul(y, 2) + y;
}

%PrepareFunctionForOptimization(mathImul2LiveInput);
mathImul2LiveInput(1);
mathImul2LiveInput(2);
%OptimizeMaglevOnNextCall(mathImul2LiveInput);
assertEquals(126, mathImul2LiveInput(42));
assertMaglevved(mathImul2LiveInput);
